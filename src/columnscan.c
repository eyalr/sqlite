/*
** The author disclaims copyright to this source code.  In place of
** a legal notice, here is a blessing:
**
**    May you do good and not evil.
**    May you find forgiveness for yourself and forgive others.
**    May you share freely, never taking more than you give.
**
*************************************************************************
** Optional execution of numeric aggregates over packed columns.
** The pager, B-tree, query planner and on-disk records are unchanged.
*/
#include "sqliteInt.h"
#ifdef SQLITE_ENABLE_COLUMN_SCAN
#include "vdbeInt.h"
#include <limits.h> /* amalgamator: keep */
#if defined(__linux__)
# include <unistd.h>
#endif
#if defined(__x86_64__) && (defined(__clang__) || __GNUC__>=8) \
    && !defined(SQLITE_COLUMN_SCAN_SCALAR) \
    && !defined(SQLITE_OMIT_FLOATING_POINT)
# define COLUMN_SCAN_X86 1
# include <immintrin.h>
#endif

/* Retain at most this many bytes per connection across all projections.
** Larger projections finish in bounded scratch space. */
#ifndef SQLITE_COLUMN_SCAN_LIMIT
# define SQLITE_COLUMN_SCAN_LIMIT (64*1024*1024)
#endif
#if SQLITE_COLUMN_SCAN_LIMIT<0 || SQLITE_COLUMN_SCAN_LIMIT>0x7fffffff
# error SQLITE_COLUMN_SCAN_LIMIT must fit in a non-negative signed int
#endif
#define COLUMN_LIMIT ((int)SQLITE_COLUMN_SCAN_LIMIT)

typedef struct ColumnBlock ColumnBlock;
typedef struct ColumnQuery ColumnQuery;
typedef struct ColumnGroups ColumnGroups;
typedef struct ColumnProjection ColumnProjection;
typedef struct ColumnList ColumnList;

typedef union ColumnValue ColumnValue;
union ColumnValue { int i; double r; };

/* Keep each new list private until all inputs have been validated. */
struct ColumnList {
  ColumnBlock *pFirst, *pLast;
  int nByte;
};
typedef void (*ColumnKernel)(ColumnQuery*, const int*, const int*, int);
typedef u32 (*ColumnMask)(ColumnQuery*, const void*, int);

/*
** A pair holds non-NULL rows or one sorted array of group totals.
** A shared block holds one vector and an optional NULL bitmap. Keep
** every row in B-tree order so that independent scans of the same
** snapshot line up exactly. An all-NULL block needs only its header.
*/
struct ColumnBlock {
  ColumnBlock *pNext;
  int nRow;
  u16 nPair;                 /* At most 16384 values per block */
  u8 isShort;                /* Signed 16-bit shared integers */
  u8 hasMask;                /* The data begins with a NULL bitmap */
  ColumnValue lo, hi;        /* Range of the filter input */
  i64 iSum;                  /* Exact total of integer addends */
};
#define COLUMN_HEADER ROUND8(sizeof(ColumnBlock))
#define COLUMN_DATA(b) ((void*)((u8*)(b)+COLUMN_HEADER))

/*
** Count zero marks an empty hash slot. Keep both totals so that COUNT(*)
** and SUM of the key can share a projection. Only the occupied entries,
** sorted by signed key, survive in the cache.
*/
typedef struct ColumnGroup ColumnGroup;
struct ColumnGroup {
  int key;
  int n;
  i64 sum;
};
struct ColumnGroups {
  int n;
  int nSlot;
  int iNext;
  int shift;                 /* High bits of the hash select a slot */
  ColumnGroup a[FLEXARRAY];
};
#define COLUMN_GROUP_BYTES(N) (offsetof(ColumnGroups,a)+(N)*sizeof(ColumnGroup))

#define COLUMN_REAL_X 1
#define COLUMN_REAL_Y 2
#define COLUMN_REAL   (COLUMN_REAL_X|COLUMN_REAL_Y)
#define COLUMN_GROUP  4
#define COLUMN_SINGLE 8
#define COLUMN_BATCH  8        /* Filters in one packed kernel call */

/* Normalize predicates to < or ==, optionally inverted. For a REAL
** comparison, exchange the operands instead of incrementing the bound. */
struct ColumnQuery {
  int iX, iY;
  int flags;
  int iMod;
  int iBound;
  int bEq;
  int bInvert;
  int bReverse;
  int bAll;
  int bSum;
  u8 shortX, shortY;          /* Integer widths of the current inputs */
  int nTerm;                  /* Number of aggregates in this scan */
  i64 nMatch;
  i64 iSum;
  double rBound;
  SumCtx real;
  ColumnKernel kernel;
  ColumnMask xMask;
  ColumnGroups *pGroup;
  const u8 *aNull;            /* Union of the two input NULL bitmaps */
};

static void columnFree(ColumnBlock *p){
  while( p ){
    ColumnBlock *pNext = p->pNext;
    sqlite3_free(p);
    p = pNext;
  }
}

/* Any allocation may fail without preventing ordinary execution. */
static void *columnAlloc(u64 sz){
  void *p;
  sqlite3BeginBenignMalloc();
  p = sqlite3Malloc(sz);
  sqlite3EndBenignMalloc();
  return p;
}

/* Append blocks in B-tree order. */
static ColumnBlock *columnAppend(ColumnList *p, int sz){
  ColumnBlock *b = columnAlloc(sz);
  if( b ){
    memset(b,0,sizeof(*b));
    if( p->pLast ){
      p->pLast->pNext = b;
    }else{
      p->pFirst = b;
    }
    p->pLast = b;
    p->nByte += sz;
  }
  return b;
}

/* Keep the remaining entries in recency order. */
static void columnDrop(sqlite3 *db, int i){
  ColumnProjection *p = &db->colScan.a[i];
  int n = --db->colScan.nEntry;
  assert( i>=0 && i<=n );
  db->colScan.nByte -= p->nByte;
  columnFree(p->pList);
  if( i<n ) memmove(p,p+1,(n-i)*sizeof(*p));
}

/*
** Fold all roots and all 32-column words together. Extra bits (including
** bits left over after eviction) only cause an extra exact check.
*/
static u32 columnBits(const ColumnProjection *p){
  return MASKBIT32(p->iX & 31) | MASKBIT32(p->iY & 31);
}

/* A shared column uses the same physical field for both inputs.
** A pair or group summary depends on both fields. */
static int columnAffected(ColumnProjection *p, Pgno root, const u32 *a){
  u32 x = p->iX, y = p->iY;
  if( root<=SCHEMA_ROOT ) return 1;
  if( p->iRoot!=root ) return 0;
  if( a==0 || x>=a[1] || y>=a[1] ) return 1;
  return (a[2+x/32] & MASKBIT32(x%32)) || (a[2+y/32] & MASKBIT32(y%32));
}

/*
** Forget affected projections, including negative entries and pending
** admission. Only a row-preserving UPDATE supplies a column mask.
** No new entries are built during a write transaction.
*/
void sqlite3ColumnScanInvalidate(sqlite3 *db, Pgno iRoot, const u32 *a){
  ColumnProjection *p = &db->colScan.pending;
  u32 m = 0;
  int i;
  if( columnAffected(p,iRoot,a) ) p->iRoot = 0;
  if( p->iRoot ) m = columnBits(p);
  for(i=db->colScan.nEntry-1; i>=0; i--){
    p = &db->colScan.a[i];
    if( columnAffected(p,iRoot,a) ){
      columnDrop(db,i);
    }else{
      m |= columnBits(p);
    }
  }
  db->colScan.mUsed = m;
  assert( db->colScan.nEntry || db->colScan.nByte==0 );
}

static int columnSame(ColumnProjection *p, Pgno root, ColumnQuery *q){
  return p->iRoot==root && p->iX==q->iX && p->iY==q->iY
      && p->flags==q->flags && p->iMod==q->iMod;
}

static void columnKeySet(
  sqlite3 *db, ColumnProjection *p, Pgno root, ColumnQuery *q
){
  p->iRoot = root;
  p->iX = q->iX;
  p->iY = q->iY;
  p->flags = q->flags;
  p->iMod = q->iMod;
  db->colScan.mUsed |= columnBits(p);
}

/* A hit moves the projection to the front, including negative entries
** for data that requires the ordinary interpreter. */
static ColumnProjection *columnFind(sqlite3 *db, Pgno root, ColumnQuery *q){
  ColumnProjection *a = db->colScan.a;
  int i;
  for(i=0; i<db->colScan.nEntry; i++){
    if( columnSame(&a[i],root,q) ){
      ColumnProjection t = a[i];
      memmove(a+1,a,i*sizeof(*a));
      *a = t;
      return a;
    }
  }
  return 0;
}

/*
** In automatic mode pack the first grouping of a column. A different
** grouping of the same key can share the raw values with later queries
** instead of filling the cache with one pair per divisor.
*/
static int columnUseShared(sqlite3 *db, Pgno root, ColumnQuery *q){
  int i;
  if( (db->flags & SQLITE_ColumnAuto)==0 ){
    return (db->flags & SQLITE_ColumnShare)!=0;
  }
  if( q->flags!=COLUMN_GROUP ) return 1;
  for(i=0; i<db->colScan.nEntry; i++){
    ColumnProjection *p = &db->colScan.a[i];
    if( p->pList && p->iRoot==root && p->iX==q->iX ) return 1;
  }
  return 0;
}

/* Allow the same maximum number of distinct inputs in both layouts. */
static int columnSlots(sqlite3 *db){
  if( db->flags & (SQLITE_ColumnShare|SQLITE_ColumnAuto) ){
    return ArraySize(db->colScan.a);
  }
  return 4;
}

/* Charge in-flight blocks against the same budget as retained ones. */
static void columnMakeRoom(sqlite3 *db, int nByte, int nSlot){
  while( db->colScan.nByte>COLUMN_LIMIT-nByte
      || db->colScan.nEntry+nSlot>columnSlots(db) ){
    columnDrop(db,db->colScan.nEntry-1);
    db->colScan.nEvict++;
  }
}

static void columnSave(
  sqlite3 *db, Pgno root, ColumnQuery *q, ColumnBlock *pList, int nByte
){
  ColumnProjection *a = db->colScan.a;
  columnMakeRoom(db,nByte,1);
  memmove(a+1,a,db->colScan.nEntry*sizeof(*a));
  columnKeySet(db,a,root,q);
  a->pList = pList;
  a->nByte = nByte;
  db->colScan.nByte += nByte;
  db->colScan.nEntry++;
}

/* Reserve about half the L1 data cache for the pair of input vectors. */
static int columnBatchSize(void){
  int n = 2048;
#if defined(__linux__) && defined(_SC_LEVEL1_DCACHE_SIZE)
  long sz = sysconf(_SC_LEVEL1_DCACHE_SIZE);
  if( sz>=4096 && sz<=262144 ) n = (int)sz / (4*sizeof(int));
#endif
  assert( n<=16384 );
  return n & ~15;
}

static SQLITE_INLINE int columnInt(const void *v, int i, int narrow){
  return narrow ? ((const i16*)v)[i] : ((const int*)v)[i];
}

static void columnTail(
  ColumnQuery *q, const int *x, const int *y, int i, int n
){
  i64 sum = 0;
  int cnt = 0;
  for(; i<n; i++){
    int v = columnInt(x,i,q->shortX);
    int b = q->bEq ? v==q->iBound : v<q->iBound;
    b ^= q->bInvert;
    if( q->aNull && (q->aNull[i/8] & (1<<(i%8))) ) b = 0;
    cnt += b;
    sum += b ? columnInt(y,i,q->shortY) : 0;
  }
  q->nMatch += cnt;
  q->iSum += sum;
}

static void columnScalar(ColumnQuery *q, const int *x, const int *y, int n){
  columnTail(q,x,y,0,n);
}

#ifdef COLUMN_SCAN_X86
/* Sign-extend narrow values in registers on the way into the kernel. */
__attribute__((target("avx2")))
static SQLITE_INLINE __m256i columnLoad8(const int *a, int i, int narrow){
  if( narrow ){
    const i16 *v = (const i16*)a;
    return _mm256_cvtepi16_epi32(_mm_loadu_si128((const __m128i*)(v+i)));
  }
  return _mm256_loadu_si256((const __m256i*)(a+i));
}

/* Even the sum of a whole block of signed shorts fits in 32 bits.
** Use 64-bit lanes for a block containing wider addends. */
__attribute__((target("avx2")))
static void columnAvx2(ColumnQuery *q, const int *x, const int *y, int n){
  __m256i bound = _mm256_set1_epi32(q->iBound);
  __m256i flip = _mm256_set1_epi32(-q->bInvert);
  __m256i sum = _mm256_setzero_si256();
  __m256i cnt = _mm256_setzero_si256();
  i64 aSum[4];
  int aCnt[8];
  int i, j;
  for(i=0; i+8<=n; i+=8){
    __m256i a = columnLoad8(x,i,q->shortX);
    __m256i m = q->bEq ? _mm256_cmpeq_epi32(a,bound)
                       : _mm256_cmpgt_epi32(bound,a);
    m = _mm256_xor_si256(m,flip);
    if( q->aNull ){
      __m256i bits = _mm256_set1_epi32(q->aNull[i/8]);
      __m256i lane = _mm256_setr_epi32(1,2,4,8,16,32,64,128);
      __m256i ok = _mm256_cmpeq_epi32(_mm256_and_si256(bits,lane),
                                      _mm256_setzero_si256());
      m = _mm256_and_si256(m,ok);
    }
    cnt = _mm256_sub_epi32(cnt,m);
    if( q->bSum ){
      __m256i v = _mm256_and_si256(columnLoad8(y,i,q->shortY),m);
      if( q->shortY ){
        sum = _mm256_add_epi32(sum,v);
      }else{
        __m128i lo = _mm256_castsi256_si128(v);
        __m128i hi = _mm256_extracti128_si256(v,1);
        sum = _mm256_add_epi64(sum,_mm256_cvtepi32_epi64(lo));
        sum = _mm256_add_epi64(sum,_mm256_cvtepi32_epi64(hi));
      }
    }
  }
  _mm256_storeu_si256((__m256i*)aCnt,cnt);
  for(j=0; j<8; j++) q->nMatch += aCnt[j];
  if( q->shortY ){
    _mm256_storeu_si256((__m256i*)aCnt,sum);
    for(j=0; j<8; j++) q->iSum += aCnt[j];
  }else{
    _mm256_storeu_si256((__m256i*)aSum,sum);
    for(j=0; j<4; j++) q->iSum += aSum[j];
  }
  columnTail(q,x,y,i,n);
}

#ifndef SQLITE_COLUMN_SCAN_NO_AVX512
__attribute__((target("avx512f")))
static SQLITE_INLINE __m512i columnLoad16(const int *a, int i, int narrow){
  if( narrow ){
    const i16 *v = (const i16*)a;
    return _mm512_cvtepi16_epi32(_mm256_loadu_si256((const __m256i*)(v+i)));
  }
  return _mm512_loadu_si512(a+i);
}

__attribute__((target("avx512f")))
static void columnAvx512(ColumnQuery *q, const int *x, const int *y, int n){
  __m512i bound = _mm512_set1_epi32(q->iBound);
  __m512i sum = _mm512_setzero_si512();
  __m512i cnt = _mm512_setzero_si512();
  __m512i one = _mm512_set1_epi32(1);
  int i;
  for(i=0; i+16<=n; i+=16){
    __m512i a = columnLoad16(x,i,q->shortX);
    __mmask16 m = q->bEq ? _mm512_cmpeq_epi32_mask(a,bound)
                         : _mm512_cmplt_epi32_mask(a,bound);
    if( q->bInvert ) m = (__mmask16)~m;
    if( q->aNull ){
      m &= ~(q->aNull[i/8] | (q->aNull[i/8+1]<<8));
    }
    cnt = _mm512_mask_add_epi32(cnt,m,cnt,one);
    if( q->bSum && q->shortY ){
      sum = _mm512_mask_add_epi32(sum,m,sum,columnLoad16(y,i,1));
    }else if( q->bSum ){
      __m512i lo = _mm512_cvtepi32_epi64(columnLoad8(y,i,0));
      __m512i hi = _mm512_cvtepi32_epi64(columnLoad8(y,i+8,0));
      sum = _mm512_mask_add_epi64(sum,(__mmask8)m,sum,lo);
      sum = _mm512_mask_add_epi64(sum,(__mmask8)(m>>8),sum,hi);
    }
  }
  q->nMatch += _mm512_reduce_add_epi32(cnt);
  q->iSum += q->shortY ? _mm512_reduce_add_epi32(sum)
                       : _mm512_reduce_add_epi64(sum);
  columnTail(q,x,y,i,n);
}

/*
** Each lane holds an 8-bit count below a 24-bit sum. At most 255
** signed shorts contribute, so neither field overflows. For wider
** inputs, subtract the block minimum and accumulate unsigned offsets
** instead. Restore the minimum only for rows selected by each filter.
** For the final reduction, interleave each count and sum as the low
** and high halves of a 64-bit integer. The 16 counts total at most
** 4080. They cannot carry into the sum. Even 16 unsigned 24-bit
** subtotals fit in a signed 32-bit integer.
*/
__attribute__((target("avx512f")))
static SQLITE_INLINE void columnPackLoop(
  ColumnQuery **a, int k, const int *x, const int *y, int n,
  const ColumnBlock *wide
){
  __m512i bound[COLUMN_BATCH], acc[COLUMN_BATCH];
  __m512i one = _mm512_set1_epi32(1);
  const u8 *mask = a[0]->aNull;
  int i, j;
  assert( n/16<256 );
  for(j=0; j<k; j++){
    bound[j] = _mm512_set1_epi32(a[j]->iBound);
    acc[j] = _mm512_setzero_si512();
  }
  for(i=0; i+16<=n; i+=16){
    __m512i key = columnLoad16(x,i,a[0]->shortX);
    __m512i v = columnLoad16(y,i,wide==0);
    __mmask16 valid = 0xffff;
    if( wide ) v = _mm512_sub_epi32(v,_mm512_set1_epi32(wide->lo.i));
    if( mask ) valid = (__mmask16)~(mask[i/8] | (mask[i/8+1]<<8));
    v = _mm512_or_si512(_mm512_slli_epi32(v,8),one);
    for(j=0; j<k; j++){
      __mmask16 m = _mm512_cmplt_epi32_mask(key,bound[j]);
      acc[j] = _mm512_mask_add_epi32(acc[j],m & valid,acc[j],v);
    }
  }
  for(j=0; j<k; j++){
    __m512i cnt = _mm512_and_si512(acc[j],_mm512_set1_epi32(255));
    __m512i sum = wide ? _mm512_srli_epi32(acc[j],8)
                       : _mm512_srai_epi32(acc[j],8);
    i64 total = _mm512_reduce_add_epi64(_mm512_add_epi32(
        _mm512_unpacklo_epi32(cnt,sum),_mm512_unpackhi_epi32(cnt,sum)
    ));
    int count = (u32)total;
    a[j]->nMatch += count;
    a[j]->iSum += (total>>32) + (wide ? (i64)wide->lo.i * count : 0);
  }
  if( i<n ){
    for(j=0; j<k; j++) columnTail(a[j],x,y,i,n);
  }
}

/* Use constant loop bounds and keep the input width outside the loop. */
__attribute__((target("avx512f")))
static void columnPackBatch(
  ColumnQuery **a, int k, const int *x, const int *y, int n,
  const ColumnBlock *wide
){
  assert( k>=1 && k<=COLUMN_BATCH );
  if( k==COLUMN_BATCH ) columnPackLoop(a,COLUMN_BATCH,x,y,n,wide);
  if( k&4 ) columnPackLoop(a,4,x,y,n,wide);
  if( k&2 ) columnPackLoop(a+(k&4),2,x,y,n,wide);
  if( k&1 ) columnAvx512(a[k-1],x,y,n);
}
#endif /* SQLITE_COLUMN_SCAN_NO_AVX512 */

/* Compare 32 rows per call. Bit 0 is the first row. Keep the mask
** width independent of the register width. Input integers are exactly
** representable as doubles. Convert them only in registers. */
__attribute__((target("avx2")))
static u32 columnMask2(ColumnQuery *q, const void *x, int i){
  __m256d bound = _mm256_set1_pd(q->rBound);
  int j;
  u32 m = 0;
  for(j=0; j<32; j+=4){
    __m256d a, b;
    if( q->flags & COLUMN_REAL_X ){
      a = _mm256_loadu_pd((const double*)x+i+j);
    }else{
      __m128i v = q->shortX
        ? _mm_cvtepi16_epi32(_mm_loadl_epi64(
            (const __m128i*)((const i16*)x+i+j)))
        : _mm_loadu_si128((const __m128i*)((const int*)x+i+j));
      a = _mm256_cvtepi32_pd(v);
    }
    b = q->bEq ? _mm256_cmp_pd(a,bound,_CMP_EQ_OQ) :
        q->bReverse ? _mm256_cmp_pd(bound,a,_CMP_LT_OQ)
                    : _mm256_cmp_pd(a,bound,_CMP_LT_OQ);
    m |= (u32)_mm256_movemask_pd(b)<<j;
  }
  return m;
}

#ifndef SQLITE_COLUMN_SCAN_NO_AVX512
__attribute__((target("avx512f")))
static u32 columnMask512(ColumnQuery *q, const void *x, int i){
  __m512d bound = _mm512_set1_pd(q->rBound);
  u32 m = 0;
  int j;
  for(j=0; j<32; j+=8){
    __m512d a = (q->flags & COLUMN_REAL_X)
              ? _mm512_loadu_pd((const double*)x+i+j)
              : _mm512_cvtepi32_pd(columnLoad8(x,i+j,q->shortX));
    __mmask8 b = q->bEq ? _mm512_cmp_pd_mask(a,bound,_CMP_EQ_OQ) :
                 q->bReverse ? _mm512_cmp_pd_mask(bound,a,_CMP_LT_OQ)
                             : _mm512_cmp_pd_mask(a,bound,_CMP_LT_OQ);
    m |= (u32)b<<j;
  }
  return m;
}
#endif /* SQLITE_COLUMN_SCAN_NO_AVX512 */
#endif /* COLUMN_SCAN_X86 */

/* Preserve the order of selected REAL addends. An integer SUM never
** needs to pass through floating point, even with a REAL predicate. */
static SQLITE_INLINE void columnRealAdd(ColumnQuery *q, const void *y, int i){
  if( q->flags & COLUMN_REAL_Y ){
    sqlite3ColumnRealStep(&q->real,((const double*)y)[i]);
  }else{
    q->iSum += columnInt(y,i,q->shortY);
  }
}

static void columnReal(ColumnQuery *q, const void *x, const void *y, int n){
  int i = 0;
#ifdef COLUMN_SCAN_X86
  if( q->xMask ){
    for(; i+32<=n; i+=32){
      u32 m = q->xMask(q,x,i);
      if( q->bInvert ) m = ~m;
      if( q->aNull ){
        /* x86 is little-endian. The bitmap need not be word-aligned. */
        u32 omit;
        memcpy(&omit,q->aNull+i/8,sizeof(omit));
        m &= ~omit;
      }
      q->nMatch += __builtin_popcount(m);
      if( !q->bSum ) continue;
      while( m ){
        columnRealAdd(q,y,i+__builtin_ctz(m));
        m &= m-1;
      }
    }
  }
#endif
  for(; i<n; i++){
    double v = (q->flags & COLUMN_REAL_X) ? ((const double*)x)[i]
                                         : columnInt(x,i,q->shortX);
    int b = q->bEq ? v==q->rBound : q->bReverse ? q->rBound<v : v<q->rBound;
    if( q->aNull && (q->aNull[i/8] & (1<<(i%8))) ) continue;
    if( q->bAll || (b ^ q->bInvert) ){
      q->nMatch++;
      if( q->bSum ) columnRealAdd(q,y,i);
    }
  }
}

/* Select the widest available kernel. The width of the decoded inputs
** may change between blocks or between the initial scan and a hit. */
static void columnKernel(sqlite3 *db, ColumnQuery *q){
  db->colScan.zKernel = "scalar";
  if( q->flags==COLUMN_GROUP ) return;
  q->kernel = columnScalar;
#ifdef COLUMN_SCAN_X86
  if( q->bAll && (q->flags & COLUMN_REAL) ) return;
#ifndef SQLITE_COLUMN_SCAN_NO_AVX512
  if( __builtin_cpu_supports("avx512f") ){
    db->colScan.zKernel = "avx512f";
    q->kernel = columnAvx512;
    q->xMask = columnMask512;
    return;
  }
#endif
  if( __builtin_cpu_supports("avx2") ){
    db->colScan.zKernel = "avx2";
    q->kernel = columnAvx2;
    q->xMask = columnMask2;
  }
#endif
}

/* Recognize a direct physical column or the integer remainder of one.
** Only the group key may include a remainder. */
static int columnKey(Expr *e, SrcItem *s, int *pMod){
  if( pMod && e->op==TK_REM ){
    Expr *d = e->pRight;
    if( d->op!=TK_INTEGER || !ExprUseUValue(d) || d->u.iValue<1 ) return -1;
    *pMod = d->u.iValue;
    e = e->pLeft;
  }
  if( (e->op!=TK_COLUMN && e->op!=TK_AGG_COLUMN)
   || e->iTable!=s->iCursor || e->iColumn<0
   || e->iColumn>=s->pSTab->nCol
   || s->pSTab->aCol[e->iColumn].affinity==SQLITE_AFF_REAL
  ) return -1;
  return e->iColumn;
}

/*
** Add an alternative output loop only for SELECT key, SUM(value) or
** COUNT(*) from a single rowid table grouped by that same ascending key.
** P4 on Rewind describes the projection. P3 is the output loop address.
** The sorter plan remains intact if execution declines the fast path.
*/
void sqlite3ColumnGroupPlan(
  Parse *pParse, Select *p, AggInfo *agg, int addr, int end
){
  Vdbe *v = pParse->pVdbe;
  Op *r;
  SrcItem *s;
  Expr *f;
  FuncDef *def;
  int x, y, bSum;
  int mod = 0, mod2 = 0;
  u32 *a;
  if( pParse->db->mallocFailed || addr<1 || p->pSrc->nSrc!=1
   || p->pPrior || p->pNext || p->pLimit || p->iLimit
   || !p->pGroupBy || p->pWhere || p->pHaving || (p->selFlags & SF_Distinct)
   || p->pGroupBy->nExpr!=1 || p->pGroupBy->a[0].fg.sortFlags
   || p->pEList->nExpr!=2 || agg->nFunc!=1
   || agg->aFunc[0].iDistinct>=0 || agg->aFunc[0].iOBTab>=0
  ) return;
  r = sqlite3VdbeGetOp(v,addr);
  s = &p->pSrc->a[0];
  if( r->opcode!=OP_Rewind || r->p1!=s->iCursor || r->p3
   || r->p4type!=P4_NOTUSED || !IsOrdinaryTable(s->pSTab)
   || !HasRowid(s->pSTab) || (s->pSTab->tabFlags & TF_HasGenerated)
  ) return;
  f = p->pEList->a[1].pExpr;
  def = agg->aFunc[0].pFunc;
  if( f!=agg->aFunc[0].pFExpr || f->op!=TK_AGG_FUNCTION
   || ExprHasProperty(f,EP_WinFunc|EP_Distinct)
   || !def || (def->funcFlags & SQLITE_FUNC_BUILTIN)==0
  ) return;
  x = columnKey(p->pGroupBy->a[0].pExpr,s,&mod);
  if( x<0 ) return;
  /* GROUP BY 1 may have replaced the first result expression with a
  ** reference to the register containing the group key. */
  if( p->pGroupBy->a[0].u.x.iOrderByCol!=1
   && (x!=columnKey(p->pEList->a[0].pExpr,s,&mod2) || mod!=mod2)
  ) return;
  bSum = strcmp(def->zName,"sum")==0;
  if( bSum && f->x.pList && f->x.pList->nExpr==1 ){
    y = columnKey(f->x.pList->a[0].pExpr,s,0);
    if( y<0 ) return;
  }else if( strcmp(def->zName,"count")==0 && !f->x.pList ){
    y = x;
  }else{
    return;
  }
  a = sqlite3DbMallocRawNN(pParse->db,5*sizeof(u32));
  if( a==0 ) return;
  a[0] = 4;
  a[1] = x;
  a[2] = y;
  a[3] = bSum;
  a[4] = mod;
  sqlite3VdbeChangeP4(v,addr,(char*)a,P4_INTARRAY);
  sqlite3VdbeChangeP3(v,addr,sqlite3VdbeCurrentAddr(v));
  sqlite3VdbeAddOp2(v,OP_ResultRow,pParse->nMem+1,2);
  pParse->nMem += 2;
  sqlite3VdbeGoto(v,addr);
  sqlite3VdbeGoto(v,end);
}

/* Write one row and branch to ResultRow, or jump to the end of SELECT.
** The bounded result survives cache eviction and early statement reset
** releases it with the cursor. */
int sqlite3ColumnGroupRow(Vdbe *v, Op *r){
  ColumnGroups *g = v->apCsr[r->p1]->pGroups;
  Mem *out = &v->aMem[v->aOp[r->p3].p1];
  assert( v->aOp[r->p3].opcode==OP_ResultRow );
  assert( r->p4type==P4_INTARRAY );
  if( g->iNext<g->n ){
    ColumnGroup *p = &g->a[g->iNext++];
    sqlite3VdbeMemSetInt64(out,p->key);
    sqlite3VdbeMemSetInt64(out+1,r->p4.ai[3] ? p->sum : p->n);
    return r->p3;
  }
  return r->p3+2;
}

/*
** Match one aggregate step to its finalizer. A failed FILTER must jump
** to the next term or to Next. Never skip an intervening expression.
*/
static int columnTerm(
  Vdbe *v, Op **pp, Op *stop, Op *end, ColumnQuery *q
){
  Op *col = *pp;
  Op *p = col+1;
  Op *arg;
  Op *cmp = 0;
  FuncDef *f;
  if( col>=stop || col->opcode!=OP_Column || col->p1!=stop->p1 || col->p5
   || end->p4type!=P4_FUNCDEF
   || (v->aMem[end->p1].flags & MEM_Null)==0
  ) return 0;
  f = end->p4.pFunc;
  if( (f->funcFlags & SQLITE_FUNC_BUILTIN)==0 ) return 0;
  q->bSum = strcmp(f->zName,"sum")==0;
  if( !q->bSum && strcmp(f->zName,"count")!=0 ) return 0;
  q->iX = col->p2;
#ifndef SQLITE_OMIT_FLOATING_POINT
  if( p->opcode==OP_RealAffinity && p->p1==col->p3 ){
    q->flags |= COLUMN_REAL_X;
    p++;
  }
#endif
  if( p->opcode==OP_AggStep || p->opcode==OP_AggStep1 ){
    arg = col;
    q->bAll = 1;
    q->iBound = INT_MIN;
    q->bInvert = 1;
    if( q->flags & COLUMN_REAL_X ) q->flags |= COLUMN_REAL_Y;
  }else{
    if( p->p3!=col->p3 || p->p1==p->p3
     || (p->p5 & (SQLITE_JUMPIFNULL|SQLITE_NULLEQ))!=SQLITE_JUMPIFNULL
    ) return 0;
    switch( p->opcode ){
      case OP_Ge: case OP_Gt: case OP_Le: case OP_Lt:
      case OP_Eq: case OP_Ne: break;
      default: return 0;
    }
    cmp = p++;
    if( p->opcode==OP_ReleaseReg ) p++;
    arg = 0;
    if( p->opcode==OP_Column ){
      if( p->p1!=col->p1 || p->p5 || p->p3==cmp->p1 ) return 0;
      arg = p++;
#ifndef SQLITE_OMIT_FLOATING_POINT
      if( p->opcode==OP_RealAffinity && p->p1==arg->p3 ){
        q->flags |= COLUMN_REAL_Y;
        p++;
      }
#endif
    }else if( q->flags & COLUMN_REAL_X ){
      q->flags |= COLUMN_REAL_Y;
    }
  }
  if( p>=stop || (p->opcode!=OP_AggStep && p->opcode!=OP_AggStep1)
   || p->p1!=0 || p->p3!=end->p1 || p->p5!=(arg!=0)
   || (arg && p->p2!=arg->p3) || (!arg && q->bSum)
   || (p->opcode==OP_AggStep ? p->p4.pFunc : p->p4.pCtx->pFunc)!=f
  ) return 0;
  q->iY = arg ? arg->p2 : q->iX;
  p++;
  if( p->opcode==OP_ReleaseReg ) p++;
  if( p>stop || (cmp && cmp->p2!=p-v->aOp) ) return 0;
  *pp = p;
  if( cmp ){
    Mem *m = &v->aMem[cmp->p1];
    int op = cmp->opcode;
    q->bEq = op==OP_Ne || op==OP_Eq;
    q->bInvert = op==OP_Eq || op==OP_Lt || op==OP_Le;
    if( q->flags & COLUMN_REAL ){
      if( m->flags & MEM_Real ){
        q->rBound = m->u.r;
      }else if( (m->flags & MEM_Int) && m->u.i>=-9007199254740992LL
             && m->u.i<=9007199254740992LL ){
        q->rBound = (double)m->u.i;
      }else{
        return 0;
      }
      q->bReverse = op==OP_Gt || op==OP_Le;
      q->bInvert ^= q->bReverse;
    }else{
      if( (m->flags & MEM_Int)==0 || m->u.i<INT_MIN || m->u.i>INT_MAX ){
        return 0;
      }
      q->iBound = (int)m->u.i;
      if( op==OP_Gt || op==OP_Le ){
        if( q->iBound==INT_MAX ) return 0;
        q->iBound++;
      }
      q->rBound = q->iBound;
    }
  }
  return 1;
}

/*
** The entire loop must consist of compatible aggregates. Every term
** uses the same physical columns and NULL rules. COUNT(*) uses the
** filter input for both roles. Check all finalizers before scanning.
*/
static ColumnQuery *columnMatch(Vdbe *v, Op *r, ColumnQuery *aLocal){
  ColumnQuery *q = aLocal;
  int i;
  Op *a = v->aOp;
  Op *p = r+1;
  Op *end;
  int n = 0;
  int addr = (int)(r-a);
  if( v->nCursor!=1
   || (addr!=3 && (addr!=4 || a[3].opcode!=OP_Explain))
   || a[1].opcode!=OP_Null || a[2].opcode!=OP_OpenRead
   || a[2].p1!=r->p1 || a[2].p3!=0 || a[2].p5!=0
   || r->p2<addr+4 || r->p2>=v->nOp-1
  ) return 0;
  end = &a[r->p2];
  if( end[-1].opcode!=OP_Next || end[-1].p1!=r->p1
   || end[-1].p2!=addr+1 || end[-1].p5!=SQLITE_STMTSTATUS_FULLSCAN_STEP
  ) return 0;
  /* Count finalizers because several results can share a single step.
  ** Keep small queries on the stack. */
  while( n<v->nOp-r->p2-1 && end[n].opcode==OP_AggFinal ) n++;
  if( !n ) return 0;
  if( n>COLUMN_BATCH ){
    q = columnAlloc((u64)n*sizeof(*q));
    if( !q ) return 0;
  }
  memset(q,0,n*sizeof(*q));
  for(i=0; i<n; i++){
    ColumnQuery *t = &q[i];
    if( !columnTerm(v,&p,end-1,end+i,t) ) break;
    if( i && (q->bAll || t->bAll || t->iX!=q->iX || t->iY!=q->iY
           || t->flags!=q->flags) ) break;
  }
  if( i!=n || p!=end-1 ){
    if( q!=aLocal ) sqlite3_free(q);
    return 0;
  }
  q->nTerm = n;
  return q;
}

/*
** Read the word ending with this integer. Even the first field follows
** at least two header bytes and the rowid. Discard the leading bytes
** before sign extension.
*/
static SQLITE_INLINE int columnInteger(const u8 *end, u32 sign){
  u32 bits = sqlite3Get4byte(end-4);
  return (int)((bits & (sign-1)) - (bits & sign));
}

/*
** Read a numeric field directly into its native vector width. Use
** SQLite's general decoder for wide integers and floating point.
*/
static SQLITE_INLINE int columnRead(
  const u8 *z, int t, int real, ColumnValue *v
){
  int x;
  assert( t>=0 && t<=9 );
  if( (u32)t-1<4 ){
    x = columnInteger(z+t,1u<<(8*t-1));
  }else if( t==0 || t>=8 ){
    x = t==9;
  }else{
    Mem m;
    if( !real ) return 0;
    sqlite3VdbeSerialGet(z,t,&m);
    if( m.flags & MEM_Null ) return 0;
    v->r = t==7 ? m.u.r : (double)m.u.i;
    return 1;
  }
  if( real ) v->r = (double)x;
  else v->i = x;
  return 1;
}

static SQLITE_INLINE void columnWrite(void *a, int i, int real, ColumnValue v){
  if( real ) ((double*)a)[i] = v.r;
  else ((int*)a)[i] = v.i;
}

/* Each leaf run starts with all its rows counted as non-NULL. */
static SQLITE_INLINE void columnPut(
  ColumnBlock *b, int real, int nBatch, int i, int t, ColumnValue v
){
  u8 *a = COLUMN_DATA(b);
  assert( i<nBatch );
  columnWrite(a+ROUND8(nBatch/8),i,real,v);
  if( !t ){
    b->nPair--;
    a[i/8] |= 1<<(i%8);
  }
}

/* Return the local record in a table leaf cell. Check offsets before
** forming pointers. A multi-byte payload length needs up to nine bytes.
** Skip the rowid without decoding it. Its ninth byte is always final. */
static SQLITE_INLINE const u8 *columnRecord(
  const BtColumnPage *p, const u8 *cell, u32 *pn
){
  u32 off = (cell[0]<<8) | cell[1];
  const u8 *z, *end;
  u32 n;
  int i;
  if( off<p->iFirst || off>=p->nUsable ) return 0;
  z = p->aData + off;
  end = p->aData + p->nUsable;
  if( *z>=128 && end-z<9 ) return 0;
  z += getVarint32(z,n);
  if( n<2 || n>p->maxLocal || end-z<=n ) return 0;
  end -= n;
  for(i=0; z<end; i++){
    if( *z++<128 || i==8 ){
      *pn = n;
      return z;
    }
  }
  return 0;
}

/*
** Reuse the ending offsets and sign bits of two ordinary integers
** when the header through the last requested field matches exactly.
** Still check the payload length for every row. If the last field
** ends the record, the minimum and maximum lengths are equal.
** The mask selects the header length and every serial type
** through both fields. A zero mask disables reuse.
*/
typedef struct ColumnHeader ColumnHeader;
struct ColumnHeader {
  u64 mask, key;
  u32 nMin, nMax;
  u32 endX, endY, signX, signY;
};

/*
** Locate both fields before decoding either one. All accepted header
** entries are single bytes. Their combined length fits in a u32, so
** checking the final offset bounds every earlier field as well.
*/
static SQLITE_INLINE int columnDecode(
  const u8 *z, u32 n, ColumnQuery *q, ColumnBlock *b, int nBatch,
  ColumnBlock *b2, int row, int flags, ColumnHeader *p
){
  u32 local, off, hdr, first;
  int x = q->iX, y = q->iY;
  int rx = flags & COLUMN_REAL_X;
  int ry = flags & COLUMN_REAL_Y;
  int i, last = MAX(x,y);
  int tx, ty;
  ColumnValue a, d;
  u64 key = 0;

  if( !flags && p && n>=8 && p->mask ){
    memcpy(&key,z,8);
    key &= p->mask;
    if( key==p->key && n>=p->nMin && n<=p->nMax ){
      a.i = columnInteger(z+p->endX,p->signX);
      d.i = columnInteger(z+p->endY,p->signY);
      tx = ty = 1;  /* Both fields are non-NULL. */
      goto store;
    }
  }
  hdr = off = z[0];
  if( hdr>=128 || hdr>n || last+1>=(int)hdr ) return 0;
  for(i=0; i<MIN(x,y); i++){
    if( z[i+1]>=128 ) return 0;
    off += sqlite3SmallTypeSizes[z[i+1]];
  }
  first = off;
  for(; i<last; i++){
    if( z[i+1]>=128 ) return 0;
    off += sqlite3SmallTypeSizes[z[i+1]];
  }
  tx = z[x+1];
  ty = z[y+1];
  if( tx>9 || ty>9 ) return 0;
  local = off + sqlite3SmallTypeSizes[z[last+1]];
  if( local>n || (last+2==(int)hdr && local!=n) ) return 0;
  if( !columnRead(z+(x<y ? first : off),tx,rx,&a) ) return 0;
  if( x==y ){
    if( (!rx)!=(!ry) ) return 0;
    d = a;
  }else if( !columnRead(z+(y<x ? first : off),ty,ry,&d) ){
    return 0;
  }
  if( !flags && key && (u32)tx-1<4 && (u32)ty-1<4 ){
    p->key = key;
    p->nMin = local;
    p->nMax = last+2==(int)hdr ? local : 0xffffffff;
    p->endX = (x<y ? first : off) + tx;
    p->endY = (y<x ? first : off) + ty;
    p->signX = 1u<<(8*tx-1);
    p->signY = 1u<<(8*ty-1);
  }
store:
  if( b2 ){
    columnPut(b,rx,nBatch,row,tx,a);
    if( x!=y ) columnPut(b2,ry,nBatch,row,ty,d);
    return 1;
  }
  if( !tx || !ty ) return q->flags!=COLUMN_GROUP;
  if( !nBatch ) return 1;
  /* Each half of a pair can hold the wider of its two inputs. */
  i = nBatch*(rx || ry ? sizeof(double) : sizeof(int));
  columnWrite(COLUMN_DATA(b),b->nPair,rx,a);
  columnWrite((u8*)COLUMN_DATA(b)+i,b->nPair,ry,d);
  b->nPair++;
  return 1;
}

/*
** Decode a block in runs bounded by both the current leaf and the
** remaining vector capacity. Do not allocate or call the B-tree while
** using a borrowed page. Return false for an unsupported record. On
** success *pRc is the result of advancing past the final run.
*/
static SQLITE_INLINE int columnFill(
  BtCursor *c, ColumnQuery *q, ColumnBlock *b, int nBatch,
  ColumnBlock *b2, int *pRc, int flags
){
  int rc;
  int last = MAX(q->iX,q->iY);
  ColumnHeader plan = {0};
  if( !flags && (u32)last<7 ) memset(&plan.mask,0xff,last+2);
  do{
    BtColumnPage page;
    int n = sqlite3BtreeColumnPage(c,&page);
    int i;
    if( !n ) return 0;
    if( n>nBatch-b->nRow ) n = nBatch-b->nRow;
    if( b2 ){
      assert( (b==b2)==(q->iX==q->iY) );
      b->nPair += n;
      if( b2!=b ) b2->nPair += n;
    }
    for(i=0; i<n; i++){
      u32 size;
      const u8 *z = columnRecord(&page,page.aCell+2*i,&size);
      if( !z || !columnDecode(z,size,q,b,nBatch,b2,b->nRow+i,flags,&plan) ){
        return 0;
      }
    }
    b->nRow += n;
    rc = sqlite3BtreeColumnNext(c,n);
  }while( rc==SQLITE_OK && b->nRow<nBatch );
  if( b2 ) b2->nRow = b->nRow;
  *pRc = rc;
  return 1;
}

/* Choose once per block. With constant zero flags the compiler can
** remove both REAL conversions and double stores from the integer loop.
** The same decoder checks every serial type in either case. */
static SQLITE_INLINE int columnLoad(
  BtCursor *c, ColumnQuery *q, ColumnBlock *b, int nBatch,
  ColumnBlock *b2, int *pRc
){
  if( !(q->flags & COLUMN_REAL) ){
    return columnFill(c,q,b,nBatch,b2,pRc,0);
  }
  return columnFill(c,q,b,nBatch,b2,pRc,q->flags);
}

/* Admission samples leave the cursor on the record being tested. */
static int columnSample(BtCursor *c, ColumnQuery *q){
  BtColumnPage page;
  const u8 *z;
  u32 n;
  if( !sqlite3BtreeColumnPage(c,&page) ) return 0;
  z = columnRecord(&page,page.aCell,&n);
  return z && columnDecode(z,n,q,0,0,0,0,q->flags,0);
}

/*
** Sample both ends of the table. On larger tables, also try the rows
** nearest the quarter points of the rowid range. This is an admission
** check only. Every row is still validated during the forward scan.
** SQLITE_DONE means the original program must run. Propagate errors.
*/
static int columnProbe(BtCursor *c, ColumnQuery *q, i64 nEst){
  i64 first = sqlite3BtreeIntegerKey(c);
  int rc, res;
  if( !columnSample(c,q) ) return SQLITE_DONE;
  rc = sqlite3BtreeLast(c,&res);
  if( rc ) return rc;
  if( res || !columnSample(c,q) ) return SQLITE_DONE;
  if( nEst>=4096 ){
    i64 last = sqlite3BtreeIntegerKey(c);
    u64 step = ((u64)last-(u64)first)/4;
    int i;
    /* Unsigned arithmetic also covers the full signed rowid range. */
    for(i=1; i<=3 && step; i++){
      i64 key = (i64)((u64)first+i*step);
      rc = sqlite3BtreeTableMoveto(c,key,0,&res);
      if( rc ) return rc;
      if( sqlite3BtreeEof(c) || !columnSample(c,q) ){
        return SQLITE_DONE;
      }
    }
  }
  rc = sqlite3BtreeFirst(c,&res);
  if( rc ) return rc;
  return res ? SQLITE_DONE : SQLITE_OK;
}

/*
** Use the B-tree estimate only to choose a plan. Never use it for a
** result or as an allocation size. Protect existing projections from
** scans that cannot fit. If a miss would displace another projection,
** require a second request before evicting the older entry.
*/
static int columnPlan(
  sqlite3 *db, Pgno root, BtCursor *c, ColumnQuery *q,
  int sz, int nSlot, int nPinned, int *pRetain
){
  i64 n = sqlite3BtreeRowCountEst(c);
  i64 nByte;
  int rc;
  db->colScan.nEstimate = n>INT_MAX ? INT_MAX : (int)n;
  /* A second use on the same snapshot can pay for packing even a
  ** tiny table. Autocommit without retention cannot get a cache hit. */
  if( n>INT_MAX || (n>=0 && n<(q->flags==COLUMN_GROUP ? 16 : 128)
   && (!*pRetain || !columnSame(&db->colScan.pending,root,q))) ){
    if( *pRetain && n<=INT_MAX ){
      columnKeySet(db,&db->colScan.pending,root,q);
    }
    db->colScan.nBypass++;
    db->colScan.zDecision = "size";
    return SQLITE_DONE;
  }
  db->colScan.nProbe++;
  rc = columnProbe(c,q,n);
  if( rc==SQLITE_DONE ){
    db->colScan.nReject++;
    db->colScan.zDecision = "rejected";
    if( *pRetain && db->colScan.nEntry<columnSlots(db) ){
      columnSave(db,root,q,0,0);
    }
  }
  if( rc || !*pRetain || n<0 ) return rc;
  /* For grouped totals sz is zero. Check their size after counting the
  ** distinct keys, since a row estimate cannot predict it. */
  nByte = (1+(n-1)/db->colScan.nBatch)*sz;
  if( nByte>COLUMN_LIMIT-nPinned ){
    *pRetain = 0;
    db->colScan.nBudget++;
    db->colScan.zDecision = "budget";
  }else if( (db->colScan.nEntry+nSlot>columnSlots(db)
          || nByte>COLUMN_LIMIT-db->colScan.nByte)
         && !columnSame(&db->colScan.pending,root,q)
  ){
    *pRetain = 0;
    columnKeySet(db,&db->colScan.pending,root,q);
    db->colScan.nDefer++;
    db->colScan.zDecision = "deferred";
  }else{
    db->colScan.pending.iRoot = 0;
  }
  return SQLITE_OK;
}

/*
** Fibonacci hashing spreads consecutive keys across the table. Use
** the remaining bits for an odd stride, which visits every slot in a
** power-of-two table. Compare the full signed key on collisions.
*/
static SQLITE_INLINE ColumnGroup *columnGroupFind(ColumnGroups *g, int key){
  u32 h = (u32)key * 0x9e3779b9u;
  u32 mask = g->nSlot-1;
  u32 i = h>>g->shift;
  while( g->a[i].n && g->a[i].key!=key ){
    i = (i+(h|1)) & mask;
  }
  return &g->a[i];
}

/* Keep at least half the table free, both to bound the load factor
** and to supply the scratch space for sorting. Limit transient storage
** even when the connection has disabled retention. */
static ColumnGroups *columnGroupGrow(ColumnGroups *old){
  int shift = old ? old->shift-1 : 32-6;  /* Start with 64 slots */
  int n = 1<<(32-shift);
  ColumnGroups *g;
  int i;
  if( (u64)n*sizeof(ColumnGroup)>MAX(COLUMN_LIMIT,65536) ) return 0;
  g = columnAlloc(COLUMN_GROUP_BYTES(n));
  if( !g ) return 0;
  memset(g,0,COLUMN_GROUP_BYTES(n));
  g->nSlot = n;
  g->shift = shift;
  if( old ){
    g->n = old->n;
    for(i=0; i<old->nSlot; i++){
      ColumnGroup *p = &old->a[i];
      if( p->n ) *columnGroupFind(g,p->key) = *p;
    }
    sqlite3_free(old);
  }
  return g;
}

/* Consume either layout after releasing the borrowed B-tree page.
** The input row limit bounds both the count and the signed sum. */
static int columnGroupAccumulate(
  ColumnQuery *q, const void *x, const void *y, int n
){
  ColumnGroups *g = q->pGroup;
  int i;
  for(i=0; i<n; i++){
    int k = columnInt(x,i,q->shortX);
    ColumnGroup *p;
    if( q->iMod ) k %= q->iMod;
    p = columnGroupFind(g,k);
    if( p->n==0 ){
      if( g->n==g->nSlot/2 ){
        g = columnGroupGrow(g);
        if( !g ) return 0;
        q->pGroup = g;
        p = columnGroupFind(g,k);
      }
      g->n++;
      p->key = k;
    }
    p->n++;
    p->sum += columnInt(y,i,q->shortY);
  }
  return 1;
}

/* Compact the occupied slots in place. Four stable byte passes order
** just the distinct keys. Flip the sign bit to put negatives first. */
static int columnGroupSort(sqlite3 *db, ColumnGroups *g){
  ColumnGroup *a = g->a;
  int i, n = 0, shift;
  for(i=0; i<g->nSlot; i++){
    if( a[i].n ) a[n++] = a[i];
  }
  assert( n==g->n && n<=g->nSlot/2 );
  for(shift=0; shift<32; shift+=8){
    int pos[256] = {0};
    int next = 0;
    ColumnGroup *b = a==g->a ? a+n : g->a;
    if( AtomicLoad(&db->u1.isInterrupted) ) return SQLITE_INTERRUPT;
    for(i=0; i<n; i++){
      u32 k = (u32)a[i].key ^ 0x80000000u;
      pos[(k>>shift)&255]++;
    }
    for(i=0; i<256; i++){
      int cnt = pos[i];
      pos[i] = next;
      next += cnt;
    }
    for(i=0; i<n; i++){
      u32 k = (u32)a[i].key ^ 0x80000000u;
      b[pos[(k>>shift)&255]++] = a[i];
    }
    a = b;
  }
  assert( a==g->a );
  return SQLITE_DONE;
}

/* Replace the input scratch block with a compact copy of the totals.
** If the copy does not fit, the cursor still owns a complete result. */
static int columnGroupSave(
  sqlite3 *db, ColumnGroups *g, ColumnList *list, int nRow
){
  ColumnBlock *b;
  int sz = COLUMN_HEADER + COLUMN_GROUP_BYTES(g->n);
  if( sz>COLUMN_LIMIT ) return 0;
  columnFree(list->pFirst);
  memset(list,0,sizeof(*list));
  columnMakeRoom(db,sz,0);
  b = columnAppend(list,sz);
  if( !b ) return 0;
  b->nRow = nRow;
  memcpy(COLUMN_DATA(b),g,COLUMN_GROUP_BYTES(g->n));
  return 1;
}

/*
** One input of a shared scan. A hit borrows blocks from the front of
** the LRU. A miss owns a private list until the whole scan succeeds.
** Never keep a pointer into the LRU array across a lookup or eviction.
*/
typedef struct ColumnInput ColumnInput;
struct ColumnInput {
  ColumnBlock *pRead;
  ColumnList list;
  int iCol;
  int real;
  int isNew;
};

static void columnInputKey(ColumnQuery *key, ColumnInput *p){
  key->iX = key->iY = p->iCol;
  key->flags = COLUMN_SINGLE | (p->real ? COLUMN_REAL : 0);
  key->iMod = 0;
}

/* Return the number of slots needed. Reserve space for each missing
** input and protect any borrowed blocks from eviction during the scan. */
static int columnInputs(
  sqlite3 *db, Pgno root, ColumnQuery *q, ColumnInput *a, int nInput,
  int *pSize, int *pPinned
){
  int i, nSlot = 0;
  int n = db->colScan.nBatch;
  *pSize = 0;
  for(i=0; i<nInput; i++){
    ColumnInput *p = &a[i];
    ColumnQuery key;
    ColumnProjection *hit;
    p->iCol = i ? q->iY : q->iX;
    p->real = q->flags & (i ? COLUMN_REAL_Y : COLUMN_REAL_X);
    columnInputKey(&key,p);
    hit = columnFind(db,root,&key);
    if( hit ){
      p->pRead = hit->pList;
      *pPinned += hit->nByte;
    }else{
      /* Estimate the minimum. Check the exact size before each allocation. */
      p->isNew = 1;
      *pSize += COLUMN_HEADER + n*(p->real ? sizeof(double) : sizeof(i16));
      nSlot++;
    }
  }
  return nSlot;
}

/*
** Summarize a pair of dense vectors, or a single shared column (x==y).
** NULL placeholders are zero. They leave the sum unchanged and can
** only widen the range. Keep this pass separate from record decoding
** so the compiler can vectorize the integer reductions.
*/
static void columnSummary(
  ColumnBlock *b, const void *x, const void *y, int n, int flags
){
  int i;
  if( flags & COLUMN_REAL_X ){
    const double *a = x;
    double lo = a[0], hi = a[0];
    for(i=1; i<n; i++){
      if( a[i]<lo ) lo = a[i];
      if( a[i]>hi ) hi = a[i];
    }
    b->lo.r = lo;
    b->hi.r = hi;
  }else{
    const int *a = x;
    int lo = INT_MAX, hi = INT_MIN;
    for(i=0; i<n; i++){
      if( a[i]<lo ) lo = a[i];
      if( a[i]>hi ) hi = a[i];
    }
    b->lo.i = lo;
    b->hi.i = hi;
  }
  if( !(flags & COLUMN_REAL_Y) ){
    const int *a = y;
    i64 sum = 0;
    for(i=0; i<n; i++) sum += a[i];
    b->iSum = sum;
  }
}

/*
** Return true if the block is finished. A range containing the bound
** does not prove equality. For a full match, y must already exclude
** every row where x is NULL. Pairs and single inputs have x==y.
** Always visit selected REAL addends in their original order.
*/
static int columnReduce(ColumnQuery *q, ColumnBlock *x, ColumnBlock *y){
  assert( x->nPair && y->nPair );
  if( !q->bAll ){
    double lo = (q->flags & COLUMN_REAL_X) ? x->lo.r : x->lo.i;
    double hi = (q->flags & COLUMN_REAL_X) ? x->hi.r : x->hi.i;
    double v = q->rBound;
    int any, all;
    if( q->bEq ){
      any = lo<=v && v<=hi;
      all = lo==v && hi==v;
    }else if( q->bReverse ){
      any = v<hi;
      all = v<lo;
    }else{
      any = lo<v;
      all = hi<v;
    }
    if( any!=all ) return 0;
    if( !(all ^ q->bInvert) ) return 1;
  }
  if( x!=y && x->nPair!=x->nRow ) return 0;
  if( q->bSum ){
    if( q->flags & COLUMN_REAL_Y ) return 0;
    q->iSum += y->iSum;
  }
  q->nMatch += y->nPair;
  return 1;
}

static void columnRun(ColumnQuery *q, void *x, void *y, int n){
  if( q->flags & COLUMN_REAL ){
    columnReal(q,x,y,n);
  }else{
    q->kernel(q,x,y,n);
  }
}

/*
** Apply every filter while the block is resident. Collect only unresolved,
** packable terms in the batch, so a summary hit or a different comparison
** does not split a vector pass. Return false on interruption or if the
** group table cannot grow.
*/
static int columnEval(
  sqlite3 *db, ColumnQuery *q, void *x, void *y, int n,
  ColumnBlock *bx, ColumnBlock *by
){
  int i;
#if defined(COLUMN_SCAN_X86) && !defined(SQLITE_COLUMN_SCAN_NO_AVX512)
  ColumnQuery *a[COLUMN_BATCH];
  int k = 0;
  /* Only a separately summarized addend bounds the wide offsets. */
  int pack = q->nTerm>1 && !(q->flags & COLUMN_REAL)
          && q->kernel==columnAvx512 && n>=16 && n/16<256
          && (q->shortY || (bx && bx!=by
           && ((i64)by->hi.i - by->lo.i)*(n/16)<(1<<24)));
#endif
  if( q->pGroup ) return columnGroupAccumulate(q,x,y,n);
  if( q->nTerm==1 ){
    if( !bx || !columnReduce(q,bx,by) ) columnRun(q,x,y,n);
    return 1;
  }
  for(i=0; i<q->nTerm; i++){
    ColumnQuery *t = &q[i];
    if( (i&31)==31 && AtomicLoad(&db->u1.isInterrupted) ) return 0;
    if( bx && columnReduce(t,bx,by) ) continue;
    t->shortX = q->shortX;
    t->shortY = q->shortY;
    t->aNull = q->aNull;
#if defined(COLUMN_SCAN_X86) && !defined(SQLITE_COLUMN_SCAN_NO_AVX512)
    if( pack && !t->bEq && !t->bInvert ){
      a[k++] = t;
      if( k==COLUMN_BATCH ){
        columnPackBatch(a,k,x,y,n,q->shortY ? 0 : by);
        k = 0;
      }
      continue;
    }
#endif
    columnRun(t,x,y,n);
  }
#if defined(COLUMN_SCAN_X86) && !defined(SQLITE_COLUMN_SCAN_NO_AVX512)
  if( k ) columnPackBatch(a,k,x,y,n,q->shortY ? 0 : by);
#endif
  return 1;
}

/* Retain only populated rows and omit empty NULL masks. Use the
** integer range to choose the narrowest lossless storage width. */
static int columnStore(
  sqlite3 *db, ColumnInput *p, ColumnBlock *src, int nNew,
  int nPinned, int *pnByte
){
  ColumnBlock *b;
  int n = src->nRow;
  int prefix = ROUND8(db->colScan.nBatch/8);
  int mask = src->nPair<n ? prefix : 0;
  u8 *data = (u8*)COLUMN_DATA(src) + prefix;
  const int *a = (const int*)data;
  int width = p->real ? sizeof(double) : sizeof(int);
  int i, sz;
  if( src->nPair ){
    columnSummary(src,data,data,n,p->real ? COLUMN_REAL : 0);
    if( !p->real && src->lo.i>=-32768 && src->hi.i<=32767 ){
      width = sizeof(i16);
    }
  }
  sz = COLUMN_HEADER + (src->nPair ? mask + n*width : 0);
  if( sz>COLUMN_LIMIT-nPinned-*pnByte ) return 0;
  *pnByte += sz;
  columnMakeRoom(db,*pnByte,nNew);
  b = columnAppend(&p->list,sz);
  if( !b ) return 0;
  assert( src->pNext==0 );
  *b = *src;
  if( !b->nPair ) return 1;
  b->hasMask = mask!=0;
  b->isShort = width==sizeof(i16);
  if( mask ) memcpy(COLUMN_DATA(b),COLUMN_DATA(src),mask);
  if( b->isShort ){
    i16 *v = (i16*)((u8*)COLUMN_DATA(b) + mask);
    for(i=0; i<n; i++) v[i] = (i16)a[i];
  }else{
    memcpy((u8*)COLUMN_DATA(b)+mask,data,n*width);
  }
  return 1;
}

/* Read shared columns at their stored widths. The union of the NULL
** masks, if needed, lives only until the end of the current block. */
static int columnApply(
  sqlite3 *db, ColumnQuery *q, ColumnBlock *x, ColumnBlock *y,
  int prefix, u8 *tmp, int summarized
){
  int n = x->nRow;
  u8 *vx = COLUMN_DATA(x);
  u8 *vy = COLUMN_DATA(y);
  u8 *mx = x->nPair<n ? vx : 0;
  u8 *my = y->nPair<n ? vy : 0;
  int i;
  if( n!=y->nRow || (q->pGroup && (mx || my)) ) return 0;
  if( !x->nPair || !y->nPair ) return 1;
  if( x->hasMask ) vx += prefix;
  if( y->hasMask ) vy += prefix;
  q->shortX = x->isShort;
  q->shortY = y->isShort;
  q->aNull = mx ? mx : my;
  if( mx && my && mx!=my ){
    for(i=0; i<(n+7)/8; i++) tmp[i] = mx[i] | my[i];
    q->aNull = tmp;
  }
  return columnEval(db,q,vx,vy,n,summarized ? x : 0,y);
}

/*
** Read only the missing inputs in one forward traversal. If all inputs
** are present, do not touch the B-tree. Check block boundaries even
** though retained vectors normally have identical lengths. Return
** SQLITE_DONE on success and SQLITE_OK to run the original program.
*/
static int columnShared(
  sqlite3 *db, VdbeCursor *cur, ColumnQuery *q, ColumnInput *a,
  int nInput, int nNew, int nPinned, int *pnRow
){
  BtCursor *c = cur->uc.pCursor;
  ColumnQuery load;
  ColumnBlock *b[2];
  int nBatch = db->colScan.nBatch;
  int prefix = ROUND8(nBatch/8);
  int stride = COLUMN_HEADER + prefix + nBatch*sizeof(double);
  int first = a[0].isNew ? 0 : 1;
  int nByte = 0, retain = nNew>0;
  int i, rc = SQLITE_OK;
  u8 *mem;

  /* Only missing columns need decode buffers. The final bitmap holds
  ** the union of two NULL masks when both are present. */
  mem = columnAlloc(nNew*stride + prefix);
  if( !mem ) return SQLITE_OK;
  if( nNew==1 ) columnInputKey(&load,&a[first]);
  do{
    if( AtomicLoad(&db->u1.isInterrupted) ){
      rc = SQLITE_INTERRUPT;
      goto shared_end;
    }
    for(i=0; i<nInput; i++){
      if( a[i].isNew ){
        b[i] = (ColumnBlock*)(mem + (i-first)*stride);
        memset(b[i],0,COLUMN_HEADER+prefix);
        b[i]->hasMask = 1;
      }else{
        b[i] = a[i].pRead;
        if( !b[i] ) goto shared_end;
        a[i].pRead = b[i]->pNext;
      }
    }
    if( nNew ){
      ColumnQuery *fields = nNew==1 ? &load : q;
      ColumnBlock *other = nNew==1 ? b[first] : b[1];
      if( !columnLoad(c,fields,b[first],nBatch,other,&rc) ) goto shared_reject;
      if( rc!=SQLITE_OK && rc!=SQLITE_DONE ) goto shared_end;
    }else if( !a[0].pRead ){
      rc = SQLITE_DONE;
    }
    for(i=0; i<nInput && retain; i++){
      if( a[i].isNew ){
        retain = columnStore(db,&a[i],b[i],nNew,nPinned,&nByte);
        if( !retain ){
          /* Release both incomplete lists before streaming the rest. */
          int j;
          for(j=0; j<nInput; j++){
            columnFree(a[j].list.pFirst);
            a[j].list.pFirst = 0;
          }
        }
      }
    }
    /* Use the same compact vectors and summaries on the first scan
    ** and on cache hits. Keep both scratch inputs until storage succeeds. */
    if( retain ){
      for(i=0; i<nInput; i++){
        if( a[i].isNew ) b[i] = a[i].list.pLast;
      }
    }
    if( nInput==1 ) b[1] = b[0];
    if( *pnRow>INT_MAX-b[0]->nRow
     || !columnApply(db,q,b[0],b[1],prefix,mem+nNew*stride,!nNew || retain)
    ) goto shared_reject;
    *pnRow += b[0]->nRow;
  }while( rc==SQLITE_OK );
  if( a[0].pRead || a[1].pRead ) goto shared_reject;
  db->colScan.nReuse += nInput-nNew;
  if( nNew<nInput && nNew ) db->colScan.nPartial++;
  if( !nNew ){
    db->colScan.nHit++;
    db->colScan.zDecision = "hit";
  }else if( retain ){
    for(i=0; i<nInput; i++){
      ColumnList *p = &a[i].list;
      if( !a[i].isNew ) continue;
      columnInputKey(&load,&a[i]);
      columnSave(db,cur->pgnoRoot,&load,p->pFirst,p->nByte);
      p->pFirst = 0;
    }
    db->colScan.nColumn += nNew;
    db->colScan.nBuild++;
    db->colScan.zDecision = nNew<nInput ? "partial" : "build";
  }else{
    db->colScan.nStream++;
    db->colScan.zDecision = "stream";
  }
  goto shared_end;

shared_reject:
  if( AtomicLoad(&db->u1.isInterrupted) ){
    rc = SQLITE_INTERRUPT;
    goto shared_end;
  }
  rc = SQLITE_OK;
  if( !q->pGroup && db->colScan.nEntry<columnSlots(db) ){
    columnSave(db,cur->pgnoRoot,q,0,0);
  }
shared_end:
  sqlite3_free(mem);
  for(i=0; i<nInput; i++) columnFree(a[i].list.pFirst);
  return rc;
}

/*
** Return SQLITE_DONE after replacing a scan, or SQLITE_OK to rewind
** and run the original bytecode. Never expose a partial result.
*/
int sqlite3ColumnScan(Vdbe *v, Op *r, int *pnFinal){
  sqlite3 *db = v->db;
  VdbeCursor *pCur = v->apCsr[r->p1];
  BtCursor *c = pCur->uc.pCursor;
  ColumnQuery aLocal[COLUMN_BATCH];
  ColumnQuery *q = aLocal;
  ColumnProjection *hit;
  ColumnBlock *b;
  ColumnList list = {0};
  int i;
  int nBatch, sz;
  int nRow = 0;
  int rc = SQLITE_OK;
  int empty;
  int adaptive = (db->flags & SQLITE_ColumnAdapt)!=0;
  int retain = !db->autoCommit || (db->flags & SQLITE_ColumnReuse)!=0;
  int group;
  int shared, nSlot = 1, nPinned = 0, nInput = 0, szLoad;
  ColumnInput aInput[2];

  /* Leave progress callbacks and nested or writable statements alone. */
  if( !v->readOnly || v->pFrame || db->nVdbeExec!=1 || db->nVdbeWrite
   || sizeof(int)!=4 || sizeof(double)!=8
#ifndef SQLITE_OMIT_PROGRESS_CALLBACK
   || db->xProgress
#endif
   || sqlite3BtreeSharable(db->aDb[0].pBt)
   || sqlite3BtreeTxnState(db->aDb[0].pBt)!=SQLITE_TXN_READ
  ) return SQLITE_OK;
  if( r->p4type==P4_INTARRAY && r->p3 ){
    memset(q,0,sizeof(*q));
    q->iX = r->p4.ai[1];
    q->iY = r->p4.ai[2];
    q->iMod = r->p4.ai[4];
    q->flags = COLUMN_GROUP;
  }else{
    q = columnMatch(v,r,aLocal);
    if( !q ) return SQLITE_OK;
  }

  db->colScan.zDecision = 0;
  db->colScan.nEstimate = 0;
  db->colScan.zKernel = 0;
  if( !db->colScan.nInt ) db->colScan.nInt = columnBatchSize();
  hit = retain ? columnFind(db,pCur->pgnoRoot,q) : 0;
  if( hit && !hit->pList ){
    db->colScan.zDecision = "negative";
    goto scan_end;
  }
  shared = retain && !hit && columnUseShared(db,pCur->pgnoRoot,q);
  group = q->flags==COLUMN_GROUP;
  sz = COLUMN_HEADER + 2*db->colScan.nInt*sizeof(int);
  szLoad = group ? 0 : sz;
  nBatch = db->colScan.nInt;
  if( shared || (q->flags & COLUMN_REAL) ) nBatch /= 2;
  db->colScan.nBatch = nBatch;
  if( shared ){
    if( q->iX==q->iY && (q->flags & COLUMN_REAL)
     && (q->flags & COLUMN_REAL)!=COLUMN_REAL
    ){
      goto scan_end;
    }
    memset(aInput,0,sizeof(aInput));
    nInput = q->iX==q->iY ? 1 : 2;
    nSlot = columnInputs(db,pCur->pgnoRoot,q,aInput,nInput,&szLoad,&nPinned);
  }else if( hit ){
    nSlot = 0;
  }
  if( nSlot ){
    rc = sqlite3BtreeFirst(c,&empty);
    if( rc!=SQLITE_OK || empty ){
      db->colScan.zDecision = rc ? "error" : "empty";
      goto scan_end;
    }
    if( adaptive ){
      rc = columnPlan(db,pCur->pgnoRoot,c,q,szLoad,nSlot,nPinned,&retain);
      if( rc!=SQLITE_OK ){
        if( rc==SQLITE_DONE ){
          rc = SQLITE_OK;
        }else{
          db->colScan.zDecision = "error";
        }
        goto scan_end;
      }
    }
  }
  if( shared && !retain ){
    shared = 0;
    if( !(q->flags & COLUMN_REAL) ) nBatch = db->colScan.nInt;
    db->colScan.nBatch = nBatch;
  }
  if( group ){
    if( hit ){
      int size = hit->nByte-COLUMN_HEADER;
      q->pGroup = columnAlloc(size);
      if( !q->pGroup ) return SQLITE_OK;
      memcpy(q->pGroup,COLUMN_DATA(hit->pList),size);
      nRow = hit->pList->nRow;
    }else{
      q->pGroup = columnGroupGrow(0);
      if( !q->pGroup ) return SQLITE_OK;
    }
  }
  columnKernel(db,q);
  for(i=1; i<q->nTerm; i++){
    q[i].kernel = q->kernel;
    q[i].xMask = q->xMask;
  }
  if( shared ){
    rc = columnShared(db,pCur,q,aInput,nInput,nSlot,nPinned,&nRow);
    if( rc!=SQLITE_DONE ) goto scan_failed;
  }else if( !group || !hit ){
    /* Grouping consumes the vectors once and retains only the totals. */
    int keep = retain && !group;
    b = hit ? hit->pList : 0;
    do{
      if( AtomicLoad(&db->u1.isInterrupted) ){
        rc = SQLITE_INTERRUPT;
        goto scan_failed;
      }
      if( !hit ){
        if( keep && sz>COLUMN_LIMIT-list.nByte ) keep = retain = 0;
        if( keep ) columnMakeRoom(db,list.nByte+sz,0);
        if( !keep && list.pFirst ){
          b = list.pFirst;
          columnFree(b->pNext);
          memset(b,0,sizeof(*b));
        }else{
          b = columnAppend(&list,sz);
          if( !b ) goto scan_failed;
        }
        if( !columnLoad(c,q,b,nBatch,0,&rc) ) goto unsupported;
        if( rc!=SQLITE_OK && rc!=SQLITE_DONE ) goto scan_failed;
      }
      /* At most INT_MAX signed 32-bit addends cannot overflow i64. */
      if( nRow>INT_MAX-b->nRow ) goto unsupported;
      if( b->nPair ){
        u8 *x = COLUMN_DATA(b);
        u8 *y = x + db->colScan.nInt*sizeof(int);
        if( !hit && keep ) columnSummary(b,x,y,b->nPair,q->flags);
        if( !columnEval(db,q,x,y,b->nPair,keep ? b : 0,b) ){
          rc = AtomicLoad(&db->u1.isInterrupted) ? SQLITE_INTERRUPT : SQLITE_OK;
          goto scan_failed;
        }
      }
      nRow += b->nRow;
      b = b->pNext;
    }while( hit ? b!=0 : rc!=SQLITE_DONE );
  }
  if( group && !hit ){
    rc = columnGroupSort(db,q->pGroup);
    if( rc!=SQLITE_DONE ) goto scan_failed;
    if( retain && !shared ){
      retain = columnGroupSave(db,q->pGroup,&list,nRow);
    }
  }
  if( !shared ){
    if( hit ){
      db->colScan.nHit++;
      db->colScan.zDecision = "hit";
    }else if( retain ){
      columnSave(db,pCur->pgnoRoot,q,list.pFirst,list.nByte);
      db->colScan.nBuild++;
      db->colScan.zDecision = "build";
    }else{
      columnFree(list.pFirst);
      db->colScan.nStream++;
      if( !db->colScan.zDecision ) db->colScan.zDecision = "stream";
    }
  }
  if( q->flags & COLUMN_REAL ) db->colScan.nReal++;
  if( q->pGroup ){
    pCur->pGroups = q->pGroup;
    q->pGroup = 0;
    db->colScan.nGroup++;
  }else{
    *pnFinal = q->nTerm;
    for(i=0; i<q->nTerm; i++){
      Mem *out = &v->aMem[v->aOp[r->p2+i].p1];
      ColumnQuery *t = &q[i];
      if( !t->bSum ){
        sqlite3VdbeMemSetInt64(out,t->nMatch);
      }else if( t->nMatch ){
        if( t->flags & COLUMN_REAL_Y ){
          sqlite3VdbeMemSetDouble(out,sqlite3ColumnRealValue(&t->real));
        }else{
          sqlite3VdbeMemSetInt64(out,t->iSum);
        }
      }
    }
  }
  pCur->nullRow = 1;
  pCur->cacheStatus = CACHE_STALE;
  v->aCounter[SQLITE_STMTSTATUS_FULLSCAN_STEP] += nRow-1;
#ifdef SQLITE_ENABLE_STMT_SCANSTATUS
  if( IS_STMT_SCANSTATUS(db) ) r[1].nExec += nRow;
#endif
  rc = SQLITE_DONE;
  goto scan_end;

unsupported:
  rc = SQLITE_OK;
  if( retain && !hit ) columnSave(db,pCur->pgnoRoot,q,0,0);
scan_failed:
  columnFree(list.pFirst);
  db->colScan.zDecision = rc ? "error" : "fallback";
  if( rc==SQLITE_OK ) db->colScan.nFallback++;
scan_end:
  if( q->pGroup ) sqlite3_free(q->pGroup);
  if( q!=aLocal ) sqlite3_free(q);
  return rc;
}
#endif /* SQLITE_ENABLE_COLUMN_SCAN */
