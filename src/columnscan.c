/*
** The author disclaims copyright to this source code.  In place of
** a legal notice, here is a blessing:
**
**    May you do good and not evil.
**    May you find forgiveness for yourself and forgive others.
**    May you share freely, never taking more than you give.
**
*************************************************************************
** Optional execution of simple integer aggregates over packed columns.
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
    && !defined(SQLITE_COLUMN_SCAN_SCALAR)
# define COLUMN_SCAN_X86 1
# include <immintrin.h>
#endif

/* Retain at most this many bytes per connection in a read transaction.
** Autocommit statements and larger projections reuse a single block. */
#ifndef SQLITE_COLUMN_SCAN_LIMIT
# define SQLITE_COLUMN_SCAN_LIMIT (64*1024*1024)
#endif
#if SQLITE_COLUMN_SCAN_LIMIT<0 || SQLITE_COLUMN_SCAN_LIMIT>0x7fffffff
# error SQLITE_COLUMN_SCAN_LIMIT must fit in a non-negative signed int
#endif

typedef struct ColumnBlock ColumnBlock;
typedef struct ColumnQuery ColumnQuery;
typedef void (*ColumnKernel)(ColumnQuery*, const int*, const int*, int);

/* Each block contains the non-NULL pairs for nRow input rows. Omit
** rows with a NULL in either field, independently of the filter bound.
** For COUNT(*) use the filtered column for both X and Y. */
struct ColumnBlock {
  ColumnBlock *pNext;
  int nRow;
  int nPair;
  int a[FLEXARRAY];           /* X followed by Y at offset nBatch */
};

/* Normalize comparisons to (X < iBound) or (X == iBound), optionally
** inverted. No filter is equivalent to NOT (X < INT_MIN). */
struct ColumnQuery {
  int iX, iY;
  int iBound;
  int bEq;
  int bInvert;
  int bSum;
  i64 nMatch;
  i64 iSum;
};

static void columnFree(ColumnBlock *p){
  while( p ){
    ColumnBlock *pNext = p->pNext;
    sqlite3_free(p);
    p = pNext;
  }
}

/* Called on a write upgrade, transaction end, or explicit cache release. */
void sqlite3ColumnScanClear(sqlite3 *db){
  ColumnBlock *p = db->colScan.pList;
  db->colScan.pList = 0;
  db->colScan.iRoot = 0;
  db->colScan.nByte = 0;
  columnFree(p);
}

/* Reserve about half the L1 data cache for the pair of input vectors.
** Round down to a multiple of the widest vector size. */
static int columnBatchSize(void){
  int n = 2048;
#if defined(__linux__) && defined(_SC_LEVEL1_DCACHE_SIZE)
  long sz = sysconf(_SC_LEVEL1_DCACHE_SIZE);
  if( sz>=4096 && sz<=262144 ) n = (int)sz / (4*sizeof(int));
#endif
  return n & ~15;
}

static void columnScalar(ColumnQuery *q, const int *x, const int *y, int n){
  int i;
  i64 sum = 0;
  int cnt = 0;
  for(i=0; i<n; i++){
    int b = q->bEq ? x[i]==q->iBound : x[i]<q->iBound;
    b ^= q->bInvert;
    cnt += b;
    sum += b ? y[i] : 0;
  }
  q->nMatch += cnt;
  q->iSum += sum;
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
  columnScalar(q,x+i,y+i,n-i);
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
  columnScalar(q,x+i,y+i,n-i);
}
#endif /* SQLITE_COLUMN_SCAN_NO_AVX512 */
#endif /* COLUMN_SCAN_X86 */

static ColumnKernel columnKernel(sqlite3 *db){
#ifdef COLUMN_SCAN_X86
#ifndef SQLITE_COLUMN_SCAN_NO_AVX512
  if( __builtin_cpu_supports("avx512f") ){
    db->colScan.zKernel = "avx512f";
    return columnAvx512;
  }
#endif
  if( __builtin_cpu_supports("avx2") ){
    db->colScan.zKernel = "avx2";
    return columnAvx2;
  }
#endif
  db->colScan.zKernel = "scalar";
  return columnScalar;
}

/*
** Accept only a complete, forward, single-table aggregate loop after
** the planner has chosen a full scan. Check register flow as well as
** opcodes. No function calls, extra predicates, index accesses or
** expression evaluation may be skipped. A debug build can release a
** temporary register after a comparison or an aggregate step.
*/
static int columnMatch(Vdbe *v, Op *r, ColumnQuery *q){
  Op *a = v->aOp;
  Op *p;
  Op *end;
  Op *arg;
  FuncDef *f;
  int addr = (int)(r-a);
  if( !v->readOnly || v->nCursor!=1 || v->pFrame!=0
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
  if( p->opcode==OP_AggStep || p->opcode==OP_AggStep1 ){
    arg = &r[1];
    q->iBound = INT_MIN;
    q->bInvert = 1;
  }else{
    Mem *m;
    if( p->p3!=r[1].p3 || p->p2!=r->p2-1
     || (p->p5 & (SQLITE_JUMPIFNULL|SQLITE_NULLEQ))!=SQLITE_JUMPIFNULL
    ) return 0;
    switch( p->opcode ){
      case OP_Ge: case OP_Gt: case OP_Le: case OP_Lt:
      case OP_Eq: case OP_Ne: break;
      default: return 0;
    }
    /* The comparison jumps past the step when the predicate is false. */
    if( p->p1==p->p3 ) return 0;
    m = &v->aMem[p->p1];
    if( (m->flags & MEM_Int)==0 || m->u.i<INT_MIN || m->u.i>INT_MAX ){
      return 0;
    }
    q->iBound = (int)m->u.i;
    if( p->opcode==OP_Gt || p->opcode==OP_Le ){
      if( q->iBound==INT_MAX ) return 0;
      q->iBound++;
    }
    q->bEq = p->opcode==OP_Ne || p->opcode==OP_Eq;
    q->bInvert = p->opcode==OP_Eq || p->opcode==OP_Lt || p->opcode==OP_Le;
    p++;
    if( p->opcode==OP_ReleaseReg ) p++;
    arg = 0;
    if( p->opcode==OP_Column ){
      if( p->p1!=r->p1 || p->p5 || p->p3==r[2].p1 ) return 0;
      arg = p++;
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
  return p==end-1;
}

/*
** Decode only the prefix necessary for this pair of columns. Accept
** local records with single-byte header fields in that prefix. On any
** unfamiliar encoding, missing field, or bad length, let OP_Column handle
** the original record, including defaults, overflow and error reporting.
*/
static int columnDecode(
  BtCursor *c,
  ColumnQuery *q,
  ColumnBlock *b,
  int nBatch
){
  u32 n = sqlite3BtreePayloadSize(c);
  u32 local, off, hdr;
  const u8 *z = sqlite3BtreePayloadFetch(c,&local);
  int i, last = MAX(q->iX,q->iY);
  int x = 0, y = 0;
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
      if( t==0 ){
        skip = 1;
      }else{
        Mem m;
        if( t>4 && t!=8 && t!=9 ) return 0;
        sqlite3VdbeSerialGet(z+off,t,&m);
        if( i==q->iX ) x = (int)m.u.i;
        if( i==q->iY ) y = (int)m.u.i;
      }
    }
    off += len;
  }
  if( last+2==(int)hdr && off!=n ) return 0;
  if( !skip ){
    b->a[b->nPair] = x;
    b->a[nBatch+b->nPair] = y;
    b->nPair++;
  }
  return 1;
}

/*
** Return SQLITE_DONE if this replaces the Rewind through AggFinal
** instructions. Return SQLITE_OK to rewind and execute the original
** program. Do not publish partial results on fallback or error.
*/
int sqlite3ColumnScan(Vdbe *v, Op *r){
  sqlite3 *db = v->db;
  VdbeCursor *pCur = v->apCsr[r->p1];
  BtCursor *c = pCur->uc.pCursor;
  ColumnQuery q;
  ColumnKernel kernel;
  ColumnBlock *b;
  ColumnBlock *pList = 0;
  Mem *out;
  int nBatch, sz;
  int nRow = 0;
  int nByte = 0;
  int rc = SQLITE_OK;
  int empty;
  int retain = !db->autoCommit;

  /* Leave progress callbacks and nested or writable statements alone. */
  if( db->nVdbeExec!=1 || db->nVdbeWrite || sizeof(int)!=4
#ifndef SQLITE_OMIT_PROGRESS_CALLBACK
   || db->xProgress
#endif
   || sqlite3BtreeSharable(db->aDb[0].pBt)
   || sqlite3BtreeTxnState(db->aDb[0].pBt)!=SQLITE_TXN_READ
  ) return SQLITE_OK;
  memset(&q,0,sizeof(q));
  if( !columnMatch(v,r,&q) ) return SQLITE_OK;
  out = &v->aMem[v->aOp[r->p2].p1];
  if( (out->flags & MEM_Null)==0 ) return SQLITE_OK;

  kernel = columnKernel(db);
  if( !db->colScan.nBatch ) db->colScan.nBatch = columnBatchSize();
  nBatch = db->colScan.nBatch;
  sz = offsetof(ColumnBlock,a) + 2*nBatch*sizeof(int);
  if( retain && db->colScan.iRoot==pCur->pgnoRoot
   && db->colScan.iX==q.iX && db->colScan.iY==q.iY
  ){
    /* A matching key without any blocks denotes an unsupported encoding.
    ** Do not repeat a failed speculative scan on this snapshot. */
    if( db->colScan.pList==0 ) return SQLITE_OK;
    for(b=db->colScan.pList; b; b=b->pNext){
      if( AtomicLoad(&db->u1.isInterrupted) ) return SQLITE_INTERRUPT;
      kernel(&q,b->a,b->a+nBatch,b->nPair);
      nRow += b->nRow;
    }
    db->colScan.nHit++;
  }else{
    sqlite3ColumnScanClear(db);
    rc = sqlite3BtreeFirst(c,&empty);
    if( rc!=SQLITE_OK || empty ) return rc;
    do{
      if( AtomicLoad(&db->u1.isInterrupted) ){
        rc = SQLITE_INTERRUPT;
        goto scan_failed;
      }

      /* Once the budget is exhausted, finish with one scratch block.
      ** No incomplete projection is eligible for a later cache hit. */
      if( nByte>(int)SQLITE_COLUMN_SCAN_LIMIT-sz ) retain = 0;
      if( !retain && pList ){
        b = pList;
        columnFree(b->pNext);
        b->pNext = 0;
      }else{
        sqlite3BeginBenignMalloc();
        b = sqlite3Malloc(sz);
        sqlite3EndBenignMalloc();
        if( b==0 ) goto scan_failed;
        b->pNext = pList;
        pList = b;
        nByte += sz;
      }
      b->nPair = 0;
      b->nRow = 0;
      do{
        if( !columnDecode(c,&q,b,nBatch) ){
          if( !db->autoCommit ){
            db->colScan.iRoot = pCur->pgnoRoot;
            db->colScan.iX = q.iX;
            db->colScan.iY = q.iY;
          }
          goto scan_failed;
        }
        b->nRow++;
        rc = sqlite3BtreeNext(c,0);
      }while( rc==SQLITE_OK && b->nRow<nBatch );
      if( rc!=SQLITE_OK && rc!=SQLITE_DONE ) goto scan_failed;

      /* At most INT_MAX signed 32-bit addends cannot overflow i64,
      ** regardless of traversal or reduction order. */
      if( nRow>INT_MAX-b->nRow ){
        rc = SQLITE_OK;
        goto scan_failed;
      }
      nRow += b->nRow;
      kernel(&q,b->a,b->a+nBatch,b->nPair);
    }while( rc!=SQLITE_DONE );
    if( retain ){
      db->colScan.pList = pList;
      db->colScan.iRoot = pCur->pgnoRoot;
      db->colScan.iX = q.iX;
      db->colScan.iY = q.iY;
      db->colScan.nByte = nByte;
      db->colScan.nBuild++;
    }else{
      columnFree(pList);
      db->colScan.nStream++;
    }
  }
  if( !q.bSum || q.nMatch ){
    sqlite3VdbeMemSetInt64(out,q.bSum ? q.iSum : q.nMatch);
  }
  pCur->nullRow = 1;
  pCur->cacheStatus = CACHE_STALE;
  v->aCounter[SQLITE_STMTSTATUS_FULLSCAN_STEP] += nRow-1;
#ifdef SQLITE_ENABLE_STMT_SCANSTATUS
  if( IS_STMT_SCANSTATUS(db) ) r[1].nExec += nRow;
#endif
  return SQLITE_DONE;

scan_failed:
  columnFree(pList);
  if( rc==SQLITE_OK ) db->colScan.nFallback++;
  return rc;
}
#endif /* SQLITE_ENABLE_COLUMN_SCAN */
