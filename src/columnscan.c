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
typedef void (*ColumnKernel)(ColumnQuery*, const int*, const int*, int);
typedef unsigned (*ColumnMask)(ColumnQuery*, const double*);

/* Keep the two vectors just after the header, in B-tree traversal order.
** Numeric scans skip NULL pairs. Group scans require non-NULL inputs. */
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

/* The pager version is checked when a new B-tree transaction opens. */
void sqlite3ColumnScanClear(sqlite3 *db){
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

/* Charge in-flight blocks against the same budget as retained ones. */
static void columnMakeRoom(sqlite3 *db, int nByte, int nSlot){
  while( db->colScan.nByte>SQLITE_COLUMN_SCAN_LIMIT-nByte
      || db->colScan.nEntry+nSlot>ArraySize(db->colScan.a) ){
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

/*
** Inspect only local records with a single-byte header length and serial
** types through the last required field. Any other encoding, missing
** field or unexpected size sends the original record to OP_Column.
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
      if( t==0 ){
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
  if( !columnDecode(c,q,&b,0) ) return SQLITE_DONE;
  rc = sqlite3BtreeLast(c,&res);
  if( rc ) return rc;
  if( res || !columnDecode(c,q,&b,0) ) return SQLITE_DONE;
  if( nEst>=4096 ){
    i64 last = sqlite3BtreeIntegerKey(c);
    u64 step = ((u64)last-(u64)first)/4;
    int i;
    /* Unsigned arithmetic also covers the full signed rowid range. */
    for(i=1; i<=3 && step; i++){
      i64 key = (i64)((u64)first+i*step);
      rc = sqlite3BtreeTableMoveto(c,key,0,&res);
      if( rc ) return rc;
      if( sqlite3BtreeEof(c) || !columnDecode(c,q,&b,0) ){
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
  sqlite3 *db, Pgno root, BtCursor *c, ColumnQuery *q, int sz, int *pRetain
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
    if( *pRetain && db->colScan.nEntry<ArraySize(db->colScan.a) ){
      columnSave(db,root,q,0,0);
    }
  }
  if( rc || !*pRetain || n<0 ) return rc;
  nBlock = (int)(1+(n-1)/db->colScan.nBatch);
  if( nBlock>SQLITE_COLUMN_SCAN_LIMIT/sz ){
    *pRetain = 0;
    db->colScan.nBudget++;
    db->colScan.zDecision = "budget";
  }else if( (db->colScan.nEntry==ArraySize(db->colScan.a)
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
static int columnReduce(ColumnQuery *q, ColumnBlock *b, int nBatch){
  int *a = COLUMN_DATA(b);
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
      q->kernel(q,a,a+nBatch,b->nPair);
      if( q->nMatch ){
        g->mask |= 1u<<j;
        g->aValue[j] += q->bSum ? q->iSum : q->nMatch;
      }
    }
  }else if( q->flags & COLUMN_REAL ){
    double *x = COLUMN_DATA(b);
    columnReal(q,x,x+nBatch,b->nPair);
  }else{
    q->kernel(q,a,a+nBatch,b->nPair);
  }
  return 1;
}

#ifdef COLUMN_SCAN_TUNE
static u64 columnTime(void){
  struct timespec ts;
  if( clock_gettime(CLOCK_MONOTONIC,&ts) ) return 0;
  return (u64)ts.tv_sec*1000000000 + ts.tv_nsec;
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
  sqlite3 *db, ColumnQuery *q, ColumnBlock *b, int nBatch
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
    ok = columnReduce(j ? q : &other,b,nBatch);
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

static int columnRun(sqlite3 *db, ColumnQuery *q, ColumnBlock *b, int n){
#ifdef COLUMN_SCAN_TUNE
  if( q->nTrial>=0 && b->nRow==n && b->nPair>=n/2 ){
    return columnTrial(db,q,b,n);
  }
#else
  UNUSED_PARAMETER(db);
#endif
  return columnReduce(q,b,n);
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
  hit = retain ? columnFind(db,pCur->pgnoRoot,&q) : 0;
  if( hit && !hit->pList ){
    db->colScan.zDecision = "negative";
    sqlite3_free(q.pGroup);
    return SQLITE_OK;
  }
  if( !hit ){
    rc = sqlite3BtreeFirst(c,&empty);
    if( rc!=SQLITE_OK || empty ){
      db->colScan.zDecision = rc ? "error" : "empty";
      sqlite3_free(q.pGroup);
      return rc;
    }
    if( adaptive ){
      rc = columnPlan(db,pCur->pgnoRoot,c,&q,sz,&retain);
      if( rc!=SQLITE_OK ){
        sqlite3_free(q.pGroup);
        if( rc==SQLITE_DONE ) return SQLITE_OK;
        db->colScan.zDecision = "error";
        return rc;
      }
    }
  }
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
    }else if( hit ? hit->nByte>=8*sz : db->colScan.nEstimate>=8*nBatch ){
      q.nTrial = 0;
    }
  }
#endif
  if( hit ){
    for(b=hit->pList; b; b=b->pNext){
      if( AtomicLoad(&db->u1.isInterrupted) ){
        rc = SQLITE_INTERRUPT;
        goto scan_failed;
      }
      if( !columnRun(db,&q,b,nBatch) ) goto scan_failed;
      nRow += b->nRow;
    }
    db->colScan.nHit++;
    db->colScan.zDecision = "hit";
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
        if( !columnDecode(c,&q,b,nBatch) ) goto unsupported;
        b->nRow++;
        rc = sqlite3BtreeNext(c,0);
      }while( rc==SQLITE_OK && b->nRow<nBatch );
      if( rc!=SQLITE_OK && rc!=SQLITE_DONE ) goto scan_failed;

      /* At most INT_MAX signed 32-bit addends cannot overflow i64. */
      if( nRow>INT_MAX-b->nRow || !columnRun(db,&q,b,nBatch) ){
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
