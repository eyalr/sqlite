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
# include <time.h>
#endif
#if defined(__x86_64__) && (defined(__clang__) || __GNUC__>=8) \
    && !defined(SQLITE_COLUMN_SCAN_SCALAR) \
    && !defined(SQLITE_OMIT_FLOATING_POINT)
# define COLUMN_SCAN_X86 1
# include <immintrin.h>
#endif

#if defined(COLUMN_SCAN_X86) && !defined(SQLITE_COLUMN_SCAN_NO_AVX512) \
 && defined(__linux__) && defined(CLOCK_MONOTONIC)
# define COLUMN_SCAN_TUNE 1
#endif

/* Retain at most this many bytes per connection across all projections.
** Larger projections reuse a single block. */
#ifndef SQLITE_COLUMN_SCAN_LIMIT
# define SQLITE_COLUMN_SCAN_LIMIT (64*1024*1024)
#endif
#if SQLITE_COLUMN_SCAN_LIMIT<0 || SQLITE_COLUMN_SCAN_LIMIT>0x7fffffff
# error SQLITE_COLUMN_SCAN_LIMIT must fit in a non-negative signed int
#endif

typedef struct ColumnBlock ColumnBlock;
typedef struct ColumnQuery ColumnQuery;
typedef struct ColumnGroups ColumnGroups;
typedef struct ColumnProjection ColumnProjection;
typedef struct ColumnLayout ColumnLayout;
typedef struct ColumnPack ColumnPack;

/* Hold a private compact copy until all inputs have been validated. */
struct ColumnPack {
  ColumnBlock *pFirst, *pLast;
  int nByte;
  int failed;
  int nsCopy;                 /* Negative to request a timed sample */
};
typedef void (*ColumnKernel)(ColumnQuery*, const int*, const int*, int);
typedef unsigned (*ColumnMask)(ColumnQuery*, const double*);

/*
** A packed pair omits NULL rows. A shared block holds one native-width
** vector and a NULL bitmap. It keeps every row in B-tree order so that
** blocks from independent scans of the same snapshot line up exactly.
*/
struct ColumnBlock {
  ColumnBlock *pNext;
  int nRow;
  int nPair;
  int iMin, iMax;             /* Key range for a grouped block */
};
#define COLUMN_HEADER ROUND8(sizeof(ColumnBlock))
#define COLUMN_DATA(b) ((void*)((u8*)(b)+COLUMN_HEADER))

/* If the range fits, distinct keys map to distinct low bits even when
** the range straddles zero. The result belongs to the executing cursor. */
#define COLUMN_NGROUP 32
struct ColumnGroups {
  i64 aValue[COLUMN_NGROUP];
  u32 mask;
  int iMin, iMax;
};

#define COLUMN_REAL_X 1
#define COLUMN_REAL_Y 2
#define COLUMN_REAL   (COLUMN_REAL_X|COLUMN_REAL_Y)
#define COLUMN_GROUP  4
#define COLUMN_SINGLE 8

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
  i64 nMatch;
  i64 iSum;
  double rBound;
  SumCtx real;
  ColumnKernel kernel;
  ColumnMask xMask;
  ColumnGroups *pGroup;
  const u8 *aNull;            /* Union of the two input NULL bitmaps */
  ColumnPack *pPack;          /* Set only during a promotion */
  u64 start;                  /* Start time of a measured cache hit */
  int bObserve, hasNull;
#ifdef COLUMN_SCAN_TUNE
  int nTrial;                 /* Negative if calibration is disabled */
  int aTrial[2][7];           /* Paired times on the same input blocks */
#endif
};

static void columnFree(ColumnBlock *p){
  while( p ){
    ColumnBlock *pNext = p->pNext;
    sqlite3_free(p);
    p = pNext;
  }
}

static void columnDropLast(sqlite3 *db){
  ColumnProjection *p;
  assert( db->colScan.nEntry>0 );
  p = &db->colScan.a[--db->colScan.nEntry];
  db->colScan.nByte -= p->nByte;
  columnFree(p->pList);
}

/* Keep the key so a slow pair can be suppressed for the current streak. */
static void columnRetire(sqlite3 *db){
  ColumnLayout *s = &db->colScan.layout;
  if( s->hot.pList ){
    columnFree(s->hot.pList);
    db->colScan.nByte -= s->hot.nByte;
    s->hot.nByte = 0;
    s->hot.pList = 0;
    s->nRetire++;
  }
  s->nRepeat = 0;
  s->nTarget = 8;
}

/* The pager version is checked when a new B-tree transaction opens. */
void sqlite3ColumnScanClear(sqlite3 *db){
  ColumnLayout *s = &db->colScan.layout;
  db->colScan.nByte -= s->hot.nByte;
  columnFree(s->hot.pList);
  memset(&s->hot,0,sizeof(s->hot));
  s->nRepeat = s->nIdle = s->nTest = 0;
  s->nsShared = s->nsPair = 0;
  s->nCurrent = 0;
  memset(s->aRun,0,sizeof(s->aRun));
  memset(&s->cost,0,sizeof(s->cost));
  db->colScan.pending.iRoot = 0;
  while( db->colScan.nEntry ) columnDropLast(db);
  assert( db->colScan.nByte==0 );
}

static int columnSame(ColumnProjection *p, Pgno root, ColumnQuery *q){
  return p->iRoot==root && p->iX==q->iX && p->iY==q->iY
      && p->flags==q->flags && p->iMod==q->iMod;
}

static void columnKeySet(ColumnProjection *p, Pgno root, ColumnQuery *q){
  p->iRoot = root;
  p->iX = q->iX;
  p->iY = q->iY;
  p->flags = q->flags;
  p->iMod = q->iMod;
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

/* Allow the same maximum number of distinct inputs in both layouts. */
static int columnSlots(sqlite3 *db){
  if( db->flags & (SQLITE_ColumnShare|SQLITE_ColumnAuto) ){
    return ArraySize(db->colScan.a);
  }
  return 4;
}

/* Charge in-flight blocks against the same budget as retained ones. */
static void columnMakeRoom(sqlite3 *db, int nByte, int nSlot){
  while( db->colScan.nByte>SQLITE_COLUMN_SCAN_LIMIT-nByte
      || db->colScan.nEntry+nSlot>columnSlots(db) ){
    columnDropLast(db);
    db->colScan.nEvict++;
  }
}

static void columnSave(
  sqlite3 *db, Pgno root, ColumnQuery *q, ColumnBlock *pList, int nByte
){
  ColumnProjection *a = db->colScan.a;
  columnMakeRoom(db,nByte,1);
  memmove(a+1,a,db->colScan.nEntry*sizeof(*a));
  columnKeySet(a,root,q);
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
  return n & ~15;
}

static void columnTail(
  ColumnQuery *q, const int *x, const int *y, int i, int n
){
  i64 sum = 0;
  int cnt = 0;
  for(; i<n; i++){
    int b = q->bEq ? x[i]==q->iBound : x[i]<q->iBound;
    b ^= q->bInvert;
    if( q->aNull && (q->aNull[i/8] & (1<<(i%8))) ) b = 0;
    cnt += b;
    sum += b ? y[i] : 0;
  }
  q->nMatch += cnt;
  q->iSum += sum;
}

static void columnScalar(ColumnQuery *q, const int *x, const int *y, int n){
  columnTail(q,x,y,0,n);
}

#ifdef COLUMN_SCAN_X86
/* Accumulate in 64-bit lanes even when the inputs fit in 32 bits. */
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
    __m256i a = _mm256_loadu_si256((const __m256i*)(x+i));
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
      __m256i b = _mm256_loadu_si256((const __m256i*)(y+i));
      __m256i v = _mm256_and_si256(b,m);
      __m128i lo = _mm256_castsi256_si128(v);
      __m128i hi = _mm256_extracti128_si256(v,1);
      sum = _mm256_add_epi64(sum,_mm256_cvtepi32_epi64(lo));
      sum = _mm256_add_epi64(sum,_mm256_cvtepi32_epi64(hi));
    }
  }
  _mm256_storeu_si256((__m256i*)aCnt,cnt);
  _mm256_storeu_si256((__m256i*)aSum,sum);
  for(j=0; j<8; j++) q->nMatch += aCnt[j];
  for(j=0; j<4; j++) q->iSum += aSum[j];
  columnTail(q,x,y,i,n);
}

#ifndef SQLITE_COLUMN_SCAN_NO_AVX512
__attribute__((target("avx512f")))
static void columnAvx512(ColumnQuery *q, const int *x, const int *y, int n){
  __m512i bound = _mm512_set1_epi32(q->iBound);
  __m512i sum = _mm512_setzero_si512();
  __m512i cnt = _mm512_setzero_si512();
  __m512i one = _mm512_set1_epi32(1);
  int i;
  for(i=0; i+16<=n; i+=16){
    __m512i a = _mm512_loadu_si512(x+i);
    __mmask16 m = q->bEq ? _mm512_cmpeq_epi32_mask(a,bound)
                         : _mm512_cmplt_epi32_mask(a,bound);
    if( q->bInvert ) m = (__mmask16)~m;
    if( q->aNull ){
      m &= ~(q->aNull[i/8] | (q->aNull[i/8+1]<<8));
    }
    cnt = _mm512_mask_add_epi32(cnt,m,cnt,one);
    if( q->bSum ){
      __m512i lo = _mm512_cvtepi32_epi64(_mm256_loadu_si256(
                                         (const __m256i*)(y+i)));
      __m512i hi = _mm512_cvtepi32_epi64(_mm256_loadu_si256(
                                         (const __m256i*)(y+i+8)));
      sum = _mm512_mask_add_epi64(sum,(__mmask8)m,sum,lo);
      sum = _mm512_mask_add_epi64(sum,(__mmask8)(m>>8),sum,hi);
    }
  }
  q->nMatch += _mm512_reduce_add_epi32(cnt);
  q->iSum += _mm512_reduce_add_epi64(sum);
  columnTail(q,x,y,i,n);
}
#endif /* SQLITE_COLUMN_SCAN_NO_AVX512 */
#endif /* COLUMN_SCAN_X86 */

#ifdef COLUMN_SCAN_X86
/* Return one bit per selected row. Process set bits in increasing order
** so that a REAL sum rounds exactly as it does in sumStep(). */
__attribute__((target("avx2")))
static unsigned columnMask2(ColumnQuery *q, const double *x){
  __m256d bound = _mm256_set1_pd(q->rBound);
  int j;
  unsigned m = 0;
  for(j=0; j<8; j+=4){
    __m256d a = _mm256_loadu_pd(x+j);
    __m256d b = q->bEq ? _mm256_cmp_pd(a,bound,_CMP_EQ_OQ) :
                q->bReverse ? _mm256_cmp_pd(bound,a,_CMP_LT_OQ)
                            : _mm256_cmp_pd(a,bound,_CMP_LT_OQ);
    m |= (unsigned)_mm256_movemask_pd(b)<<j;
  }
  return q->bInvert ? m^255 : m;
}

#ifndef SQLITE_COLUMN_SCAN_NO_AVX512
__attribute__((target("avx512f")))
static unsigned columnMask512(ColumnQuery *q, const double *x){
  __m512d a = _mm512_loadu_pd(x);
  __m512d b = _mm512_set1_pd(q->rBound);
  unsigned m = q->bEq ? _mm512_cmp_pd_mask(a,b,_CMP_EQ_OQ) :
               q->bReverse ? _mm512_cmp_pd_mask(b,a,_CMP_LT_OQ)
                           : _mm512_cmp_pd_mask(a,b,_CMP_LT_OQ);
  return q->bInvert ? m^255 : m;
}
#endif
#endif

static void columnRealAdd(ColumnQuery *q, double y){
  q->nMatch++;
  if( q->bSum ){
    if( q->flags & COLUMN_REAL_Y ){
      sqlite3ColumnRealStep(&q->real,y);
    }else{
      q->iSum += (i64)y;
    }
  }
}

static void columnReal(ColumnQuery *q, double *x, double *y, int n){
  int i = 0;
#ifdef COLUMN_SCAN_X86
  if( q->xMask ){
    for(; i+8<=n; i+=8){
      unsigned m = q->xMask(q,x+i);
      if( q->aNull ) m &= ~q->aNull[i/8];
      if( !q->bSum ){
        q->nMatch += __builtin_popcount(m);
        continue;
      }
      while( m ){
        int j = __builtin_ctz(m);
        columnRealAdd(q,y[i+j]);
        m &= m-1;
      }
    }
  }
#endif
  for(; i<n; i++){
    int b = q->bEq ? x[i]==q->rBound :
            q->bReverse ? q->rBound<x[i] : x[i]<q->rBound;
    if( q->aNull && (q->aNull[i/8] & (1<<(i%8))) ) continue;
    if( q->bAll || (b ^ q->bInvert) ) columnRealAdd(q,y[i]);
  }
}

static void columnKernel(sqlite3 *db, ColumnQuery *q){
  db->colScan.zKernel = "scalar";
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
    if( d->op!=TK_INTEGER || !ExprUseUValue(d)
     || d->u.iValue<1 || d->u.iValue>COLUMN_NGROUP
    ) return -1;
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
  if( g->mask ){
    int k = g->iMin;
    int j;
    while( (g->mask & (1u<<((u32)k % COLUMN_NGROUP)))==0 ) k++;
    j = (u32)k % COLUMN_NGROUP;
    g->mask &= ~(1u<<j);
    sqlite3VdbeMemSetInt64(out,k);
    sqlite3VdbeMemSetInt64(out+1,g->aValue[j]);
    return r->p3;
  }
  return r->p3+2;
}

/*
** Check the complete aggregate loop and register flow after planning.
** Do not skip calls, additional predicates, indexes or expressions.
*/
static int columnMatch(Vdbe *v, Op *r, ColumnQuery *q){
  Op *a = v->aOp;
  Op *p;
  Op *end;
  Op *arg;
  Op *cmp = 0;
  FuncDef *f;
  int addr = (int)(r-a);
  if( v->nCursor!=1
   || (addr!=3 && (addr!=4 || a[3].opcode!=OP_Explain))
   || a[1].opcode!=OP_Null || a[2].opcode!=OP_OpenRead
   || a[2].p1!=r->p1 || a[2].p3!=0 || a[2].p5!=0
   || r->p2<addr+4 || r->p2>=v->nOp-1
  ) return 0;
  end = &a[r->p2];
  if( end->opcode!=OP_AggFinal || end->p4type!=P4_FUNCDEF
   || end[-1].opcode!=OP_Next || end[-1].p1!=r->p1
   || end[-1].p2!=addr+1 || end[-1].p5!=SQLITE_STMTSTATUS_FULLSCAN_STEP
   || r[1].opcode!=OP_Column || r[1].p1!=r->p1 || r[1].p5
  ) return 0;
  f = end->p4.pFunc;
  if( (f->funcFlags & SQLITE_FUNC_BUILTIN)==0 ) return 0;
  q->bSum = strcmp(f->zName,"sum")==0;
  if( !q->bSum && strcmp(f->zName,"count")!=0 ) return 0;
  q->iX = r[1].p2;
  p = &r[2];
#ifndef SQLITE_OMIT_FLOATING_POINT
  if( p->opcode==OP_RealAffinity && p->p1==r[1].p3 ){
    q->flags |= COLUMN_REAL_X;
    p++;
  }
#endif
  if( p->opcode==OP_AggStep || p->opcode==OP_AggStep1 ){
    arg = &r[1];
    q->bAll = 1;
    q->iBound = INT_MIN;
    q->bInvert = 1;
    if( q->flags & COLUMN_REAL_X ) q->flags |= COLUMN_REAL_Y;
  }else{
    if( p->p3!=r[1].p3 || p->p2!=r->p2-1 || p->p1==p->p3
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
      if( p->p1!=r->p1 || p->p5 || p->p3==cmp->p1 ) return 0;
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
  if( p>=end-1 || (p->opcode!=OP_AggStep && p->opcode!=OP_AggStep1)
   || p->p1!=0 || p->p3!=end->p1 || p->p5!=(arg!=0)
   || (arg && p->p2!=arg->p3) || (!arg && q->bSum)
   || (p->opcode==OP_AggStep ? p->p4.pFunc : p->p4.pCtx->pFunc)!=f
  ) return 0;
  q->iY = arg ? arg->p2 : q->iX;
  p++;
  if( p->opcode==OP_ReleaseReg ) p++;
  if( p!=end-1 ) return 0;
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
    }
  }
  return 1;
}

/* Preserve the ordinal of a NULL, even when the other column is NULL.
** Store a harmless value for lanes that SIMD loads will mask out. */
static int columnPut(
  ColumnBlock *b, int real, int nBatch, const u8 *z, int t
){
  int i = b->nRow++;
  Mem m;
  assert( i<nBatch );
  if( t>9 || (!real && t>=5 && t<=7) ) return 0;
  if( t==0 ){
    u8 *a = COLUMN_DATA(b);
    a += nBatch*(real ? sizeof(double) : sizeof(int));
    a[i/8] |= 1<<(i%8);
    m.u.i = 0;
  }else{
    sqlite3VdbeSerialGet(z,t,&m);
    if( m.flags & MEM_Null ) return 0;
    b->nPair++;
  }
  if( real ){
    ((double*)COLUMN_DATA(b))[i] = t==7 ? m.u.r : (double)m.u.i;
  }else{
    ((int*)COLUMN_DATA(b))[i] = (int)m.u.i;
  }
  return 1;
}

/*
** Inspect only local records with a single-byte header length and serial
** types through the last required field. Any other encoding, missing
** field or unexpected size sends the original record to OP_Column.
*/
static int columnDecode(
  BtCursor *c,
  ColumnQuery *q,
  ColumnBlock *b,
  int nBatch,
  ColumnBlock *b2
){
  u32 n = sqlite3BtreePayloadSize(c);
  u32 local, off, hdr;
  const u8 *z = sqlite3BtreePayloadFetch(c,&local);
  int i, last = MAX(q->iX,q->iY);
  int x = 0, y = 0;
  double rx = 0, ry = 0;
  int skip = 0;
  if( n!=local || n<2 ) return 0;
  hdr = off = z[0];
  if( hdr>=128 || hdr>n || last+1>=(int)hdr ) return 0;
  for(i=0; i<=last; i++){
    int t = z[i+1];
    u32 len;
    if( t>=128 ) return 0;
    len = sqlite3SmallTypeSizes[t];
    if( off+len>n ) return 0;
    if( i==q->iX || i==q->iY ){
      if( q->flags & COLUMN_SINGLE ){
        int isX = i==q->iX;
        int real = q->flags & (isX ? COLUMN_REAL_X : COLUMN_REAL_Y);
        if( !columnPut(isX ? b : b2,real,nBatch,z+off,t) ) return 0;
      }else if( t==0 ){
        skip = 1;
      }else{
        Mem m;
        if( t>9 ) return 0;
        sqlite3VdbeSerialGet(z+off,t,&m);
        if( q->flags & COLUMN_REAL ){
          int mask = (i==q->iX ? COLUMN_REAL_X : 0)
                   | (i==q->iY ? COLUMN_REAL_Y : 0);
          double v;
          if( (q->flags & mask)!=mask && t>=5 && t<=7 ) return 0;
          if( m.flags & MEM_Null ) return 0;
          v = t==7 ? m.u.r : (double)m.u.i;
          if( i==q->iX ) rx = v;
          if( i==q->iY ) ry = v;
        }else{
          if( t>=5 && t<=7 ) return 0;
          if( i==q->iX ) x = (int)m.u.i;
          if( i==q->iY ) y = (int)m.u.i;
        }
      }
    }
    off += len;
  }
  if( last+2==(int)hdr && off!=n ) return 0;
  if( q->flags & COLUMN_SINGLE ) return 1;
  if( skip ) return q->pGroup==0;
  if( q->pGroup ){
    if( q->iMod ) x %= q->iMod;
    if( b->iMin>x ) b->iMin = x;
    if( b->iMax<x ) b->iMax = x;
  }
  /* A zero batch size asks only for validation and the group range. */
  if( nBatch==0 ) return 1;
  if( q->flags & COLUMN_REAL ){
    double *a = COLUMN_DATA(b);
    a[b->nPair] = rx;
    a[nBatch+b->nPair] = ry;
  }else{
    int *a = COLUMN_DATA(b);
    a[b->nPair] = x;
    a[nBatch+b->nPair] = y;
  }
  b->nPair++;
  return 1;
}

/*
** Sample both ends of the table. On larger tables, also try the rows
** nearest the quarter points of the rowid range. This is an admission
** check only. Every row is still validated during the forward scan.
** SQLITE_DONE means the original program must run. Propagate errors.
*/
static int columnProbe(BtCursor *c, ColumnQuery *q, i64 nEst){
  ColumnBlock b;
  i64 first = sqlite3BtreeIntegerKey(c);
  int rc, res;
  b.iMin = INT_MAX;
  b.iMax = INT_MIN;
  if( !columnDecode(c,q,&b,0,0) ) return SQLITE_DONE;
  rc = sqlite3BtreeLast(c,&res);
  if( rc ) return rc;
  if( res || !columnDecode(c,q,&b,0,0) ) return SQLITE_DONE;
  if( nEst>=4096 ){
    i64 last = sqlite3BtreeIntegerKey(c);
    u64 step = ((u64)last-(u64)first)/4;
    int i;
    /* Unsigned arithmetic also covers the full signed rowid range. */
    for(i=1; i<=3 && step; i++){
      i64 key = (i64)((u64)first+i*step);
      rc = sqlite3BtreeTableMoveto(c,key,0,&res);
      if( rc ) return rc;
      if( sqlite3BtreeEof(c) || !columnDecode(c,q,&b,0,0) ){
        return SQLITE_DONE;
      }
    }
  }
  if( q->pGroup && (i64)b.iMax-b.iMin>=COLUMN_NGROUP ){
    return SQLITE_DONE;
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
  int nBlock;
  int rc;
  db->colScan.nEstimate = n>INT_MAX ? INT_MAX : (int)n;
  /* A second use on the same snapshot can pay for packing even a
  ** tiny table. Autocommit without retention cannot get a cache hit. */
  if( n>INT_MAX || (n>=0 && n<(q->pGroup ? 16 : 128)
   && (!*pRetain || !columnSame(&db->colScan.pending,root,q))) ){
    if( *pRetain && n<=INT_MAX ){
      columnKeySet(&db->colScan.pending,root,q);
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
  nBlock = (int)(1+(n-1)/db->colScan.nBatch);
  if( nBlock>(SQLITE_COLUMN_SCAN_LIMIT-nPinned)/sz ){
    *pRetain = 0;
    db->colScan.nBudget++;
    db->colScan.zDecision = "budget";
  }else if( (db->colScan.nEntry+nSlot>columnSlots(db)
          || nBlock>(SQLITE_COLUMN_SCAN_LIMIT-db->colScan.nByte)/sz)
         && !columnSame(&db->colScan.pending,root,q)
  ){
    *pRetain = 0;
    columnKeySet(&db->colScan.pending,root,q);
    db->colScan.nDefer++;
    db->colScan.zDecision = "deferred";
  }else{
    db->colScan.pending.iRoot = 0;
  }
  return SQLITE_OK;
}

/* Compare a block once per group while it fits in L1. A sparse or wide
** range is left to the original sorter before producing any output. */
static int columnReduce(
  ColumnQuery *q, ColumnBlock *b, void *x, void *y
){
  if( q->pGroup ){
    ColumnGroups *g = q->pGroup;
    i64 k;
    if( g->iMin>b->iMin ) g->iMin = b->iMin;
    if( g->iMax<b->iMax ) g->iMax = b->iMax;
    if( (i64)g->iMax-g->iMin>=COLUMN_NGROUP ) return 0;
    for(k=b->iMin; k<=b->iMax; k++){
      int j = (u32)k % COLUMN_NGROUP;
      q->iBound = (int)k;
      q->nMatch = q->iSum = 0;
      q->kernel(q,x,y,b->nPair);
      if( q->nMatch ){
        g->mask |= 1u<<j;
        g->aValue[j] += q->bSum ? q->iSum : q->nMatch;
      }
    }
  }else if( q->flags & COLUMN_REAL ){
    columnReal(q,x,y,b->nPair);
  }else{
    q->kernel(q,x,y,b->nPair);
  }
  return 1;
}

static u64 columnTime(void){
#if defined(__linux__) && defined(CLOCK_MONOTONIC)
  struct timespec ts;
  if( clock_gettime(CLOCK_MONOTONIC,&ts) ) return 0;
  return (u64)ts.tv_sec*1000000000 + ts.tv_nsec;
#else
  return 0;
#endif
}

static int columnMedian(int *a, int n){
  int i, j;
  for(i=1; i<n; i++){
    int v = a[i];
    for(j=i; j>0 && v<a[j-1]; j--) a[j] = a[j-1];
    a[j] = v;
  }
  return a[n/2];
}

#ifdef COLUMN_SCAN_TUNE
/* Require at least a 5 percent lead to override the widest kernel. */
static void columnChoose(sqlite3 *db, ColumnQuery *q){
  int *a = db->colScan.aTime[db->colScan.iClass];
  if( (i64)a[0]*100<=(i64)a[1]*95 ){
    q->kernel = columnAvx2;
    q->xMask = columnMask2;
    db->colScan.zKernel = "avx2";
  }
}

/*
** Compare both kernels on identical full blocks. Only the AVX-512 run
** advances the real accumulator during calibration. Alternate order to
** balance cache warming and take medians to limit scheduling noise.
*/
static SQLITE_NOINLINE int columnTrial(
  sqlite3 *db, ColumnQuery *q, ColumnBlock *b, void *x, void *y
){
  ColumnQuery other = *q;
  ColumnGroups g;
  int i, ok;
  int n = q->nTrial;
  other.kernel = columnAvx2;
  other.xMask = columnMask2;
  if( q->pGroup ){
    g = *q->pGroup;
    other.pGroup = &g;
  }
  for(i=0; i<2; i++){
    int j = (n+i)&1;
    u64 start = columnTime();
    u64 end;
    ok = columnReduce(j ? q : &other,b,x,y);
    end = columnTime();
    if( !ok ) return 0;
    if( !start || end<=start || end-start>INT_MAX ){
      q->nTrial = -1;
    }else{
      q->aTrial[j][n] = (int)(end-start);
    }
  }
  /* A disagreement must never be returned as a SQL result. */
  if( other.nMatch!=q->nMatch || other.iSum!=q->iSum
   || memcmp(&other.real,&q->real,sizeof(q->real))
   || (q->pGroup && (g.mask!=q->pGroup->mask
       || memcmp(g.aValue,q->pGroup->aValue,sizeof(g.aValue))))
  ) return 0;
  if( q->nTrial>=0 && ++q->nTrial==ArraySize(q->aTrial[0]) ){
    int *a = db->colScan.aTime[db->colScan.iClass];
    a[0] = columnMedian(q->aTrial[0],q->nTrial);
    a[1] = columnMedian(q->aTrial[1],q->nTrial);
    db->colScan.nTune++;
    columnChoose(db,q);
    q->nTrial = -1;
  }
  return 1;
}
#endif

static int columnRun(
  sqlite3 *db, ColumnQuery *q, ColumnBlock *b, void *x, void *y
){
#ifdef COLUMN_SCAN_TUNE
  int n = db->colScan.nBatch;
  if( q->nTrial>=0 && b->nRow==n && b->nPair>=n/2 ){
    return columnTrial(db,q,b,x,y);
  }
#else
  UNUSED_PARAMETER(db);
#endif
  return columnReduce(q,b,x,y);
}

/* The pair layout always uses half the data area for each vector. */
static int columnPair(sqlite3 *db, ColumnQuery *q, ColumnBlock *b){
  u8 *a = COLUMN_DATA(b);
  return columnRun(db,q,b,a,a+db->colScan.nInt*sizeof(int));
}

/*
** One input of a shared scan. A hit borrows blocks from the front of
** the LRU. A miss owns a private list until the whole scan succeeds.
** Never keep a pointer into the LRU array across a lookup or eviction.
*/
typedef struct ColumnInput ColumnInput;
struct ColumnInput {
  ColumnBlock *pRead;
  ColumnBlock *pList;
  ColumnBlock **ppNext;
  int iCol;
  int real;
  int sz;
  int nByte;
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
    p->sz = COLUMN_HEADER + n*(p->real ? sizeof(double) : sizeof(int))
          + n/8;
    columnInputKey(&key,p);
    hit = columnFind(db,root,&key);
    if( hit ){
      p->pRead = hit->pList;
      p->nByte = hit->nByte;
      *pPinned += hit->nByte;
    }else{
      p->ppNext = &p->pList;
      *pSize += p->sz;
      nSlot++;
    }
  }
  return nSlot;
}

/* Reuse the first block if the hard limit turns a fill into a stream. */
static ColumnBlock *columnAppend(ColumnInput *p, int retain, int n){
  ColumnBlock *b;
  if( !retain && p->pList ){
    b = p->pList;
    columnFree(b->pNext);
  }else{
    sqlite3BeginBenignMalloc();
    b = sqlite3Malloc(p->sz);
    sqlite3EndBenignMalloc();
    if( !b ) return 0;
    *p->ppNext = b;
    p->nByte += p->sz;
  }
  /* The previous tail may have been freed on a switch to streaming. */
  p->ppNext = &b->pNext;
  b->pNext = 0;
  b->nPair = b->nRow = 0;
  memset((u8*)b+p->sz-n/8,0,n/8);
  return b;
}

/*
** Copy a block of already normalized inputs to a private list in pair
** format. The compact copy is optional. Its construction may not evict
** even one resident column. Keep the count of logical input rows separate
** from the count of non-NULL pairs used by the reduction.
*/
static void columnPack(
  sqlite3 *db, ColumnQuery *q, ColumnBlock *src, void *x, void *y
){
  ColumnPack *p = q->pPack;
  int half = db->colScan.nInt*sizeof(int);
  int sz = COLUMN_HEADER + 2*half;
  int width = (q->flags & COLUMN_REAL) ? sizeof(double) : sizeof(int);
  int cap = half/width;
  int i = 0;
  if( p->failed ) return;
  while( i<src->nRow ){
    ColumnBlock *b = p->pLast;
    u8 *a;
    int start = i;
    int j;
    if( !b || b->nPair==cap ){
      if( p->nByte>(int)SQLITE_COLUMN_SCAN_LIMIT-db->colScan.nByte-sz ){
        p->failed = 1;
        return;
      }
      sqlite3BeginBenignMalloc();
      b = sqlite3Malloc(sz);
      sqlite3EndBenignMalloc();
      if( !b ){
        p->failed = 1;
        return;
      }
      b->pNext = 0;
      b->nPair = b->nRow = 0;
      b->iMin = INT_MAX;
      b->iMax = INT_MIN;
      if( p->pLast ){
        p->pLast->pNext = b;
      }else{
        p->pFirst = b;
      }
      p->pLast = b;
      p->nByte += sz;
    }
    a = COLUMN_DATA(b);
    j = b->nPair;
    if( !q->aNull ){
      int n = MIN(cap-j,src->nRow-i);
      memcpy(a+j*width,(u8*)x+i*width,n*width);
      memcpy(a+half+j*width,(u8*)y+i*width,n*width);
      i += n;
      j += n;
    }else{
      for(; i<src->nRow && j<cap; i++){
        if( q->aNull[i/8] & (1<<(i%8)) ) continue;
        if( q->flags & COLUMN_REAL ){
          ((double*)a)[j] = ((double*)x)[i];
          ((double*)(a+half))[j] = ((double*)y)[i];
        }else{
          ((int*)a)[j] = ((int*)x)[i];
          ((int*)(a+half))[j] = ((int*)y)[i];
        }
        j++;
      }
    }
    b->nPair = j;
    b->nRow += i-start;
    if( q->pGroup ){
      if( b->iMin>src->iMin ) b->iMin = src->iMin;
      if( b->iMax<src->iMax ) b->iMax = src->iMax;
    }
  }
}

/* Return zero if no reliable monotonic timing is available. */
static int columnElapsed(u64 start){
  u64 end = columnTime();
  return start && end>start && end-start<=INT_MAX ? (int)(end-start) : 0;
}

/*
** Follow one streak of fully resident projections. A missing input
** cancels the streak before admission. An unrelated hit can interrupt
** an established pair twice before that pair gives up its space.
** A negative nRepeat suppresses retries until the projection changes.
*/
static void columnObserve(
  sqlite3 *db, Pgno root, ColumnQuery *q, ColumnPack *p, int nReady
){
  ColumnLayout *s = &db->colScan.layout;
  if( s->hot.pList ){
    if( ++s->nIdle<3 ) return;
    columnRetire(db);
  }
  if( !columnSame(&s->hot,root,q) ){
    columnKeySet(&s->hot,root,q);
    s->nRepeat = 0;
    s->nTarget = 8;
  }
  if( nReady<2 || s->nRepeat<0 ) return;
  if( s->nRepeat==s->nTarget ){
    /* Dense and grouped inputs have a known packed size. Avoid a
    ** partial copy if the available space cannot hold all blocks. */
    if( s->nTarget==24 || q->pGroup ){
      int sz = COLUMN_HEADER + 2*db->colScan.nInt*sizeof(int);
      int nBlock = (q->flags & COLUMN_REAL) ? nReady : (nReady+1)/2;
      if( nBlock>(SQLITE_COLUMN_SCAN_LIMIT-db->colScan.nByte)/sz ){
        p->failed = 1;
      }
    }
    q->pPack = p;
  }else{
    q->bObserve = 1;
    q->start = columnTime();
  }
}

/*
** Publish only after a complete successful shared scan. Packing is
** cheaper to amortize for a nullable input, a width conversion or a
** group key computed on each scan. Wait longer for a dense pair.
*/
static void columnLearn(sqlite3 *db, ColumnQuery *q){
  ColumnLayout *s = &db->colScan.layout;
  ColumnPack *p = q->pPack;
  if( p ){
    if( p->failed ){
      columnFree(p->pFirst);
      s->nRepeat = -1;
      s->nSkip++;
      db->colScan.zDecision = "skip";
    }else{
      assert( p->pFirst && !s->hot.pList );
      s->hot.pList = p->pFirst;
      s->hot.nByte = p->nByte;
      db->colScan.nByte += p->nByte;
      s->nPromote++;
      s->nIdle = 0;
      s->nTest = -2;
      s->nsShared = columnMedian(s->aTime,ArraySize(s->aTime));
      s->nsPair = 0;
      db->colScan.zDecision = "promote";
    }
  }else if( q->bObserve ){
    if( !q->hasNull && !q->pGroup ){
      if( q->iX==q->iY ){
        s->nRepeat = -1;
        return;
      }
      if( (q->flags & COLUMN_REAL)==0
       || (q->flags & COLUMN_REAL)==COLUMN_REAL
      ){
        s->nTarget = 24;
      }
    }
    s->aTime[s->nRepeat % ArraySize(s->aTime)] = columnElapsed(q->start);
    s->nRepeat++;
  }
}

/* Exclude conversion and the first two compact hits from the comparison.
** Keep the copy only if the measured median improves by at least 5%.
** Without usable timings, rely on the reuse and pressure rules alone. */
static void columnCheckPair(sqlite3 *db, ColumnQuery *q){
  ColumnLayout *s = &db->colScan.layout;
  int n = ArraySize(s->aTime);
  db->colScan.zDecision = "compact";
  s->nHit++;
  s->nIdle = 0;
  if( s->nTest<n ){
    if( s->nTest>=0 ) s->aTime[s->nTest] = columnElapsed(q->start);
    if( ++s->nTest==n ){
      s->nsPair = columnMedian(s->aTime,n);
      if( s->nsShared && s->nsPair && (i64)s->nsPair*100>(i64)s->nsShared*95 ){
        columnRetire(db);
        s->nRepeat = -1;
        db->colScan.zDecision = "retire";
      }
    }
  }
}

/*
** Pass the native vectors directly to the kernels. Use at most one
** scratch vector to widen an integer operand or compute remainders.
** If both inputs contain NULLs, merge their masks in scratch space.
** The original vectors must remain usable in either role.
*/
static int columnApply(
  sqlite3 *db, ColumnQuery *q, ColumnBlock *x, ColumnBlock *y, u8 **ppTmp
){
  ColumnBlock b;
  int n = x->nRow;
  int nBatch = db->colScan.nBatch;
  int rx = q->flags & COLUMN_REAL_X;
  int ry = q->flags & COLUMN_REAL_Y;
  void *vx = COLUMN_DATA(x);
  void *vy = COLUMN_DATA(y);
  u8 *mx = 0, *my = 0;
  int i;
  if( n!=y->nRow ) return 0;
  if( x->nPair<n ) mx = (u8*)vx+nBatch*(rx ? sizeof(double) : sizeof(int));
  if( y->nPair<n ) my = (u8*)vy+nBatch*(ry ? sizeof(double) : sizeof(int));
  if( q->pGroup && (mx || my) ) return 0;
  if( !*ppTmp && (q->iMod || (!rx)!=(!ry) || (mx && my && mx!=my)) ){
    sqlite3BeginBenignMalloc();
    *ppTmp = sqlite3Malloc(nBatch*sizeof(double)+nBatch/8);
    sqlite3EndBenignMalloc();
    if( !*ppTmp ) return -1;
  }
  q->aNull = mx ? mx : my;
  if( mx && my && mx!=my ){
    u8 *m = *ppTmp+nBatch*sizeof(double);
    for(i=0; i<(n+7)/8; i++) m[i] = mx[i] | my[i];
    q->aNull = m;
  }
  if( q->pGroup ){
    int *a = vx;
    if( q->iMod ){
      int *v = (int*)*ppTmp;
      int mask = q->iMod-1;
      if( (q->iMod & mask)==0 ){
        /* Correct the low bits for SQLite's signed remainder. */
        for(i=0; i<n; i++){
          int r = (u32)a[i] & mask;
          v[i] = a[i]<0 && r ? r-q->iMod : r;
        }
      }else{
        for(i=0; i<n; i++) v[i] = a[i]%q->iMod;
      }
      vx = a = v;
    }
    b.iMin = b.iMax = a[0];
    for(i=1; i<n; i++){
      if( a[i]<b.iMin ) b.iMin = a[i];
      if( a[i]>b.iMax ) b.iMax = a[i];
    }
  }else if( (!rx)!=(!ry) ){
    int *a = rx ? vy : vx;
    double *v = (double*)*ppTmp;
    for(i=0; i<n; i++) v[i] = (double)a[i];
    if( rx ) vy = v;
    else vx = v;
  }
  b.nRow = b.nPair = n;
  if( q->aNull ) q->hasNull = 1;
  if( q->pPack ){
    u64 start = q->pPack->nsCopy<0 ? columnTime() : 0;
    columnPack(db,q,&b,vx,vy);
    if( start ) q->pPack->nsCopy = columnElapsed(start);
  }
  return columnRun(db,q,&b,vx,vy);
}

/*
** Count consecutive full hits for the four most recent projections.
** Keep the last completed length when a miss or another key ends a run.
** Only the keys and counters survive. No block pointers are borrowed.
*/
static void columnTrack(ColumnLayout *s, Pgno root, ColumnQuery *q){
  struct ColumnRun *a = s->aRun;
  if( !q || !columnSame(&a[0].key,root,q) ){
    int i;
    struct ColumnRun r;
    if( s->nCurrent ){
      a[0].nPast = s->nCurrent;
      s->nCurrent = 0;
    }
    if( !q ) return;
    for(i=1; i<ArraySize(s->aRun); i++){
      if( columnSame(&a[i].key,root,q) ) break;
    }
    if( i<ArraySize(s->aRun) ){
      r = a[i];
    }else{
      i--;
      memset(&r,0,sizeof(r));
      columnKeySet(&r.key,root,q);
    }
    memmove(a+1,a,i*sizeof(r));
    a[0] = r;
  }
  if( s->nCurrent<65535 ) s->nCurrent++;
}

/*
** Pack one shared block privately. Compare the two layouts on the same
** rows in alternating order. A sample never changes the SQL aggregate
** or participates in SIMD calibration. Return zero on any uncertainty.
*/
static SQLITE_NOINLINE int columnSample(
  sqlite3 *db, ColumnQuery *q, ColumnBlock *x, ColumnBlock *y,
  u8 **ppTmp, int reverse, int *pCopy, int *pSave
){
  ColumnPack p = {0};
  ColumnQuery trial = *q;
  ColumnGroups g, first;
  SumCtx real;
  i64 nMatch = 0, iSum = 0;
  int i, ok = 0;
  int ns[2];
#ifdef COLUMN_SCAN_TUNE
  trial.nTrial = -1;
#endif
  if( q->pGroup ){
    g = *q->pGroup;
    trial.pGroup = &g;
  }
  p.nsCopy = -1;
  trial.pPack = &p;
  if( columnApply(db,&trial,x,y,ppTmp)!=1 || p.failed || p.nsCopy<=0 ){
    goto sample_done;
  }
  assert( p.pFirst && !p.pFirst->pNext );
  trial.pPack = 0;
  for(i=0; i<2; i++){
    int j = i^reverse;
    int rc;
    u64 start;
    trial.nMatch = trial.iSum = 0;
    trial.real = q->real;
    if( q->pGroup ) g = *q->pGroup;
    trial.aNull = 0;
    start = columnTime();
    if( j ){
      rc = columnPair(db,&trial,p.pFirst);
    }else{
      rc = columnApply(db,&trial,x,y,ppTmp);
    }
    ns[j] = columnElapsed(start);
    if( rc!=1 || ns[j]==0 ) goto sample_done;
    if( i==0 ){
      nMatch = trial.nMatch;
      iSum = trial.iSum;
      real = trial.real;
      if( q->pGroup ) first = g;
    }else if( nMatch!=trial.nMatch || iSum!=trial.iSum
           || memcmp(&real,&trial.real,sizeof(real))
           || (q->pGroup && (first.mask!=g.mask
               || memcmp(first.aValue,g.aValue,sizeof(g.aValue))))
    ){
      goto sample_done;
    }
  }
  *pCopy = p.nsCopy;
  *pSave = ns[0]-ns[1];
  ok = 1;
sample_done:
  columnFree(p.pFirst);
  return ok;
}

/*
** Estimate the number of additional hits needed to repay conversion.
** Sample the middle of seven equal intervals, skipping the last block
** if it might be short. Use the previous run as the horizon. On a new
** key, be conservative for dense and REAL inputs. Bias the measured
** copy cost upward to allow for allocation and cold destination pages.
*/
static int columnWorthPacking(
  sqlite3 *db, ColumnQuery *q, ColumnInput *a, int nInput, int nReady
){
  ColumnLayout *s = &db->colScan.layout;
  struct ColumnCost *c = &s->cost;
  ColumnBlock *x = a[0].pRead;
  ColumnBlock *y = a[nInput-1].pRead;
  int copy[7], save[7];
  int n = MIN(nReady-1,ArraySize(copy));
  int i, pos = 0;
  int ns;
  i64 pay;
  u8 *tmp = 0;
  assert( nReady>=2 && s->nCurrent>0 );
  memset(c,0,sizeof(*c));
  s->nCheck++;
  c->nPast = s->aRun[0].nPast;
  if( c->nPast ){
    c->nFuture = MAX(0,c->nPast-s->nCurrent-1);
  }else{
    c->nFuture = s->nTarget==24 || (q->flags & COLUMN_REAL) ? 4 : 48;
  }
  ns = columnMedian(s->aTime,ArraySize(s->aTime))/nReady;
  if( !c->nFuture || !ns ) return 0;
  for(i=0; i<n; i++){
    int at = (int)((i64)(2*i+1)*(nReady-1)/(2*n));
    while( pos<at && x && y ){
      x = x->pNext;
      y = y->pNext;
      pos++;
    }
    if( !x || !y || AtomicLoad(&db->u1.isInterrupted) ) break;
    if( !columnSample(db,q,x,y,&tmp,i&1,&copy[i],&save[i]) ) break;
    c->nBlock++;
  }
  sqlite3_free(tmp);
  if( i<n ) return 0;
  c->nsCopy = columnMedian(copy,n);
  c->nsSave = columnMedian(save,n);
  if( c->nsSave>ns ) c->nsSave = ns;
  if( c->nsSave<=0 ) return 0;
  pay = ((i64)3*c->nsCopy + 2*(i64)c->nsSave-1)/(2*(i64)c->nsSave);
  c->nPayback = (int)MIN(pay,INT_MAX);
  return (i64)c->nsSave*10>=ns && pay<=c->nFuture;
}

/*
** Read only the missing inputs in one forward traversal. If all inputs
** are present, do not touch the B-tree. Check block boundaries even
** though retained vectors normally have identical lengths. Return
** SQLITE_DONE on success and SQLITE_OK to run the original program.
*/
static int columnShared(
  sqlite3 *db, VdbeCursor *cur, ColumnQuery *q, ColumnInput *a,
  int nInput, int sz, int nPinned, int *pnRow
){
  BtCursor *c = cur->uc.pCursor;
  ColumnQuery load;
  ColumnInput *missing[2];
  ColumnBlock *b[2];
  u8 *tmp = 0;
  int nBatch = db->colScan.nBatch;
  int nNew = 0;
  int nByte = 0;
  int retain = 1;
  int i, rc = SQLITE_OK;
  for(i=0; i<nInput; i++){
    if( !a[i].pRead ) missing[nNew++] = &a[i];
  }
  if( nNew ){
    columnInputKey(&load,missing[0]);
    if( nNew==2 ){
      load.iY = a[1].iCol;
      load.flags = q->flags | COLUMN_SINGLE;
    }
  }
  for(;;){
    int ok;
    if( AtomicLoad(&db->u1.isInterrupted) ){
      rc = SQLITE_INTERRUPT;
      goto shared_end;
    }
    if( nByte>(int)SQLITE_COLUMN_SCAN_LIMIT-nPinned-sz ) retain = 0;
    if( retain && nNew ){
      nByte += sz;
      columnMakeRoom(db,nByte,nNew);
    }
    for(i=0; i<nInput; i++){
      if( a[i].ppNext ){
        b[i] = columnAppend(&a[i],retain,nBatch);
        if( !b[i] ) goto shared_end;
      }else{
        b[i] = a[i].pRead;
        if( !b[i] ) goto shared_end;
        a[i].pRead = b[i]->pNext;
      }
    }
    if( nInput==1 ) b[1] = b[0];
    if( nNew ){
      ColumnBlock *first = b[missing[0]-a];
      do{
        if( !columnDecode(c,&load,first,nBatch,b[1]) ) goto shared_reject;
        rc = sqlite3BtreeNext(c,0);
      }while( rc==SQLITE_OK && first->nRow<nBatch );
      if( rc!=SQLITE_OK && rc!=SQLITE_DONE ) goto shared_end;
    }else if( a[0].pRead==0 ){
      rc = SQLITE_DONE;
    }
    if( *pnRow>INT_MAX-b[0]->nRow ) goto shared_reject;
    ok = columnApply(db,q,b[0],b[1],&tmp);
    if( ok<0 ) goto shared_end;
    if( !ok ) goto shared_reject;
    *pnRow += b[0]->nRow;
    if( rc==SQLITE_DONE ) break;
  }
  if( a[0].pRead || (nInput==2 && a[1].pRead) ) goto shared_end;
  db->colScan.nReuse += nInput-nNew;
  if( nNew<nInput && nNew ) db->colScan.nPartial++;
  if( !nNew ){
    db->colScan.nHit++;
    db->colScan.zDecision = "hit";
  }else if( retain ){
    for(i=0; i<nNew; i++){
      ColumnInput *p = missing[i];
      columnInputKey(&load,p);
      columnSave(db,cur->pgnoRoot,&load,p->pList,p->nByte);
      p->pList = 0;
    }
    db->colScan.nColumn += nNew;
    db->colScan.nBuild++;
    db->colScan.zDecision = nNew<nInput ? "partial" : "build";
  }else{
    db->colScan.nStream++;
    db->colScan.zDecision = "stream";
  }
  sqlite3_free(tmp);
  for(i=0; i<nNew; i++) columnFree(missing[i]->pList);
  return SQLITE_DONE;

shared_reject:
  if( retain && db->colScan.nEntry<columnSlots(db) ){
    columnSave(db,cur->pgnoRoot,q,0,0);
  }
shared_end:
  sqlite3_free(tmp);
  for(i=0; i<nNew; i++) columnFree(missing[i]->pList);
  return rc==SQLITE_DONE ? SQLITE_OK : rc;
}

/*
** Return SQLITE_DONE after replacing a scan, or SQLITE_OK to rewind
** and run the original bytecode. Never expose a partial result.
*/
int sqlite3ColumnScan(Vdbe *v, Op *r){
  sqlite3 *db = v->db;
  VdbeCursor *pCur = v->apCsr[r->p1];
  BtCursor *c = pCur->uc.pCursor;
  ColumnQuery q;
  ColumnProjection *hit;
  ColumnBlock *b;
  ColumnBlock *pList = 0;
  ColumnBlock **ppNext = &pList;
  Mem *out = 0;
  int nBatch, sz;
  int nRow = 0;
  int nByte = 0;
  int rc = SQLITE_OK;
  int empty;
  int adaptive = (db->flags & SQLITE_ColumnAdapt)!=0;
  int retain = !db->autoCommit || (db->flags & SQLITE_ColumnReuse)!=0;
  int automatic = retain && (db->flags & SQLITE_ColumnAuto)!=0;
  int shared = automatic || (retain && (db->flags & SQLITE_ColumnShare)!=0);
  ColumnLayout *layout = &db->colScan.layout;
  int cost = automatic && (db->flags & SQLITE_ColumnCost)!=0;
  int veto = 0;
  ColumnPack pack = {0};
  int nSlot = 1, nPinned = 0, nInput = 0, szLoad;
  int nReady = 0;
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
  memset(&q,0,sizeof(q));
  if( r->p4type==P4_INTARRAY && r->p3 ){
    q.iX = r->p4.ai[1];
    q.iY = r->p4.ai[2];
    q.bSum = r->p4.ai[3];
    q.iMod = r->p4.ai[4];
    q.flags = COLUMN_GROUP;
    q.bEq = 1;
    sqlite3BeginBenignMalloc();
    q.pGroup = sqlite3MallocZero(sizeof(ColumnGroups));
    sqlite3EndBenignMalloc();
    if( !q.pGroup ) return SQLITE_OK;
    q.pGroup->iMin = INT_MAX;
    q.pGroup->iMax = INT_MIN;
  }else{
    if( !columnMatch(v,r,&q) ) return SQLITE_OK;
    out = &v->aMem[v->aOp[r->p2].p1];
    if( (out->flags & MEM_Null)==0 ) return SQLITE_OK;
  }

  db->colScan.zDecision = 0;
  db->colScan.nEstimate = 0;
  db->colScan.zKernel = 0;
  db->colScan.iClass = -1;
  if( !db->colScan.nInt ) db->colScan.nInt = columnBatchSize();
  nBatch = db->colScan.nInt;
  if( q.flags & COLUMN_REAL ) nBatch /= 2;
  db->colScan.nBatch = nBatch;
  sz = COLUMN_HEADER + 2*db->colScan.nInt*sizeof(int);
  if( automatic && layout->hot.pList
   && columnSame(&layout->hot,pCur->pgnoRoot,&q)
  ){
    hit = &layout->hot;
    shared = 0;
  }else{
    hit = retain ? columnFind(db,pCur->pgnoRoot,&q) : 0;
  }
  if( hit && !hit->pList ){
    db->colScan.zDecision = "negative";
    sqlite3_free(q.pGroup);
    return SQLITE_OK;
  }
  szLoad = sz;
  if( shared ){
    assert( !hit );
    if( q.iX==q.iY && (q.flags & COLUMN_REAL)
     && (q.flags & COLUMN_REAL)!=COLUMN_REAL
    ){
      sqlite3_free(q.pGroup);
      return SQLITE_OK;
    }
    memset(aInput,0,sizeof(aInput));
    nInput = q.iX==q.iY ? 1 : 2;
    db->colScan.nBatch = nBatch = db->colScan.nInt/2;
    nSlot = columnInputs(db,pCur->pgnoRoot,&q,aInput,nInput,&szLoad,&nPinned);
    if( !nSlot ) nReady = aInput[0].nByte/aInput[0].sz;
  }else if( hit ){
    nSlot = 0;
    nReady = hit->nByte/sz;
  }
  if( nSlot ){
    /* Reclaim derived storage before the planner considers eviction. */
    if( cost ) columnTrack(layout,0,0);
    if( automatic ) columnRetire(db);
    rc = sqlite3BtreeFirst(c,&empty);
    if( rc!=SQLITE_OK || empty ){
      db->colScan.zDecision = rc ? "error" : "empty";
      sqlite3_free(q.pGroup);
      return rc;
    }
    if( adaptive ){
      rc = columnPlan(db,pCur->pgnoRoot,c,&q,szLoad,nSlot,nPinned,&retain);
      if( rc!=SQLITE_OK ){
        sqlite3_free(q.pGroup);
        if( rc==SQLITE_DONE ) return SQLITE_OK;
        db->colScan.zDecision = "error";
        return rc;
      }
    }
  }
  if( shared && !retain ){
    shared = 0;
    if( !(q.flags & COLUMN_REAL) ){
      db->colScan.nBatch = nBatch = db->colScan.nInt;
    }
  }
#ifndef COLUMN_SCAN_TUNE
  UNUSED_PARAMETER(nReady);
#endif
  columnKernel(db,&q);
#ifdef COLUMN_SCAN_TUNE
  q.nTrial = -1;
  if( adaptive && q.kernel==columnAvx512 && q.xMask
   && __builtin_cpu_supports("avx2")
  ){
    int i = q.pGroup ? 4 : (q.flags & COLUMN_REAL) ? 2 : 0;
    i += q.bSum;
    db->colScan.iClass = i;
    if( db->colScan.aTime[i][0] ){
      columnChoose(db,&q);
    }else if( nReady>=8 || db->colScan.nEstimate>=8*nBatch ){
      q.nTrial = 0;
    }
  }
#endif
  if( shared ){
    if( automatic && !nSlot ){
      columnObserve(db,pCur->pgnoRoot,&q,&pack,nReady);
      if( cost && q.pPack && !pack.failed
       && !columnWorthPacking(db,&q,aInput,nInput,nReady)
      ){
        q.pPack = 0;
        veto = 1;
      }
    }
    rc = columnShared(db,pCur,&q,aInput,nInput,szLoad,nPinned,&nRow);
    if( rc!=SQLITE_DONE ){
      columnFree(pack.pFirst);
      goto scan_failed;
    }
    if( veto ){
      layout->nRepeat = -1;
      layout->nReject++;
      db->colScan.zDecision = "cost";
    }else if( automatic ){
      columnLearn(db,&q);
    }
  }else if( hit ){
    if( automatic && layout->nTest<ArraySize(layout->aTime) ){
      q.start = columnTime();
    }
    for(b=hit->pList; b; b=b->pNext){
      if( AtomicLoad(&db->u1.isInterrupted) ){
        rc = SQLITE_INTERRUPT;
        goto scan_failed;
      }
      if( !columnPair(db,&q,b) ) goto scan_failed;
      nRow += b->nRow;
    }
    db->colScan.nHit++;
    db->colScan.zDecision = "hit";
    if( automatic ) columnCheckPair(db,&q);
  }else{
    do{
      if( AtomicLoad(&db->u1.isInterrupted) ){
        rc = SQLITE_INTERRUPT;
        goto scan_failed;
      }
      /* If this projection alone is too large, finish in scratch space.
      ** Retained blocks must stay in forward order for REAL sums. */
      if( nByte>(int)SQLITE_COLUMN_SCAN_LIMIT-sz ) retain = 0;
      if( !retain && pList ){
        b = pList;
        columnFree(b->pNext);
        b->pNext = 0;
      }else{
        if( retain ) columnMakeRoom(db,nByte+sz,0);
        sqlite3BeginBenignMalloc();
        b = sqlite3Malloc(sz);
        sqlite3EndBenignMalloc();
        if( b==0 ) goto scan_failed;
        *ppNext = b;
        ppNext = &b->pNext;
        b->pNext = 0;
        nByte += sz;
      }
      b->nPair = b->nRow = 0;
      b->iMin = INT_MAX;
      b->iMax = INT_MIN;
      do{
        if( !columnDecode(c,&q,b,nBatch,0) ) goto unsupported;
        b->nRow++;
        rc = sqlite3BtreeNext(c,0);
      }while( rc==SQLITE_OK && b->nRow<nBatch );
      if( rc!=SQLITE_OK && rc!=SQLITE_DONE ) goto scan_failed;

      /* At most INT_MAX signed 32-bit addends cannot overflow i64. */
      if( nRow>INT_MAX-b->nRow || !columnPair(db,&q,b) ){
        goto unsupported;
      }
      nRow += b->nRow;
    }while( rc!=SQLITE_DONE );
    if( retain ){
      columnSave(db,pCur->pgnoRoot,&q,pList,nByte);
      db->colScan.nBuild++;
      db->colScan.zDecision = "build";
    }else{
      columnFree(pList);
      db->colScan.nStream++;
      if( !db->colScan.zDecision ) db->colScan.zDecision = "stream";
    }
  }
  if( cost && !nSlot ) columnTrack(layout,pCur->pgnoRoot,&q);
  if( q.flags & COLUMN_REAL ) db->colScan.nReal++;
  if( q.pGroup ){
    pCur->pGroups = q.pGroup;
    db->colScan.nGroup++;
  }else if( !q.bSum ){
    sqlite3VdbeMemSetInt64(out,q.nMatch);
  }else if( q.nMatch ){
    if( q.flags & COLUMN_REAL_Y ){
      sqlite3VdbeMemSetDouble(out,sqlite3ColumnRealValue(&q.real));
    }else{
      sqlite3VdbeMemSetInt64(out,q.iSum);
    }
  }
  pCur->nullRow = 1;
  pCur->cacheStatus = CACHE_STALE;
  v->aCounter[SQLITE_STMTSTATUS_FULLSCAN_STEP] += nRow-1;
#ifdef SQLITE_ENABLE_STMT_SCANSTATUS
  if( IS_STMT_SCANSTATUS(db) ) r[1].nExec += nRow;
#endif
  return SQLITE_DONE;

unsupported:
  rc = SQLITE_OK;
  if( retain ) columnSave(db,pCur->pgnoRoot,&q,0,0);
scan_failed:
  sqlite3_free(q.pGroup);
  columnFree(pList);
  db->colScan.zDecision = rc ? "error" : "fallback";
  if( rc==SQLITE_OK ) db->colScan.nFallback++;
  return rc;
}
#endif /* SQLITE_ENABLE_COLUMN_SCAN */
