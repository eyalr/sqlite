/*
** The author disclaims copyright to this source code.  In place of
** a legal notice, here is a blessing:
**
**    May you do good and not evil.
**    May you find forgiveness for yourself and forgive others.
**    May you share freely, never taking more than you give.
**
*************************************************************************
** SQL benchmark for SQLITE_ENABLE_COLUMN_SCAN. Build once against each
** library. Use "create" only on a new disposable database. Run the
** variants serially on the same machine and compare result checksums.
*/
#define _POSIX_C_SOURCE 200809L
#include "sqlite3.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef sqlite3_int64 i64;
typedef sqlite3_uint64 u64;
static sqlite3 *db;
static int nRow;

static void check(int ok, const char *z){
  if( !ok ){
    fprintf(stderr,"%s (%s)\n",z,db ? sqlite3_errmsg(db) : "no database");
    exit(1);
  }
}
#define OK(x) check((x)==SQLITE_OK,#x)
static void execSql(const char *z){
  check(sqlite3_exec(db,z,0,0,0)==SQLITE_OK,z);
}
static sqlite3_stmt *prepare(const char *z){
  sqlite3_stmt *p;
  check(sqlite3_prepare_v2(db,z,-1,&p,0)==SQLITE_OK,z);
  return p;
}
static double nowMs(void){
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC,&ts);
  return 1000.0*ts.tv_sec + 1e-6*ts.tv_nsec;
}
static unsigned int randomValue(void){
  static unsigned int s = 983145;
  s ^= s<<13;
  s ^= s>>17;
  s ^= s<<5;
  return s % 10000;
}

/* Use identical distributions for the indexed and unindexed keys.
** Only the final row of mixed has a non-integer storage class. */
static void populate(int wide){
  int i;
  sqlite3_stmt *p;
  if( wide ){
    execSql("BEGIN; CREATE TABLE fact(x INT,y INT,z INT,w INT,a INT,"
            "b INT,c INT,d INT,n INT,r REAL,pad)");
    p = prepare("INSERT INTO fact VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,"
                "?2/7.0,zeroblob(40))");
    for(i=0; i<nRow; i++){
      int j;
      for(j=1; j<=8; j++) OK(sqlite3_bind_int(p,j,(int)randomValue()));
      if( wide==2 && i%5!=1 ) OK(sqlite3_bind_null(p,8));
      if( i%5 ) OK(sqlite3_bind_int(p,9,(int)randomValue()));
      else OK(sqlite3_bind_null(p,9));
      check(sqlite3_step(p)==SQLITE_DONE,"insert wide");
      OK(sqlite3_reset(p));
    }
    OK(sqlite3_finalize(p));
    execSql("COMMIT");
    return;
  }
  execSql("BEGIN; CREATE TABLE fact(x INT,y INT,z INT,n INT,mixed,r REAL,pad);"
          "CREATE TABLE dim(id INTEGER PRIMARY KEY,weight INT);"
          "WITH RECURSIVE c(i) AS (VALUES(0) UNION ALL SELECT i+1"
          " FROM c WHERE i<99) INSERT INTO dim SELECT i,i%11 FROM c");
  p = prepare("INSERT INTO fact VALUES(?1,?2,?1,?3,?4,?2/7.0,zeroblob(40))");
  for(i=0; i<nRow; i++){
    int x = randomValue();
    int y = (int)randomValue()-5000;
    OK(sqlite3_bind_int(p,1,x));
    OK(sqlite3_bind_int(p,2,y));
    if( i%5 ) OK(sqlite3_bind_int(p,3,y));
    else OK(sqlite3_bind_null(p,3));
    if( i+1==nRow ) OK(sqlite3_bind_text(p,4,"17",-1,SQLITE_STATIC));
    else OK(sqlite3_bind_int(p,4,y));
    check(sqlite3_step(p)==SQLITE_DONE,"insert");
    OK(sqlite3_reset(p));
  }
  OK(sqlite3_finalize(p));
  execSql("CREATE INDEX cover ON fact(z,y); COMMIT");
}

#define AUTO 0
#define BUILD 1
#define WARM 2
#define SERIES 3
#define WRITE 4
#define REUSE 5
#define ALTERNATE 6
#define ALTWARM 7
#define PRESSURE 8
#define BUDGET 9
#define SHARING 10
#define QSUM "SELECT sum(y) FROM fact WHERE x<?"
typedef struct Work Work;
struct Work {
  const char *zName;
  const char *zSql;
  int kind;
  int bound;
  int repeat;
};
static const Work workloads[] = {
  {"autocommit", QSUM, AUTO, 5000, 1},
  {"first", QSUM, BUILD, 5000, 1},
  {"repeat", QSUM, WARM, 5000, 1},
  {"ten_scans", QSUM, SERIES, 5000, 10},
  {"auto_ten", QSUM, AUTO, 5000, 10},
  {"reuse_ten", QSUM, REUSE, 5000, 10},
  {"alternate", QSUM, ALTERNATE, 5000, 9},
  {"alternate_warm", QSUM, ALTWARM, 5000, 9},
  {"real_first", "SELECT sum(r) FROM fact WHERE x<?", BUILD, 5000, 1},
  {"real_repeat", "SELECT sum(r) FROM fact WHERE x<?", WARM, 5000, 1},
  {"real_filter", "SELECT sum(r) FROM fact WHERE r<?", WARM, 1, 1},
  {"real_count", "SELECT count(*) FROM fact WHERE r>=?", WARM, 1, 1},
  {"group_first", "SELECT x%16,sum(y) FROM fact GROUP BY 1 ORDER BY 1",
    BUILD, 0, 1},
  {"group_count", "SELECT x%16,count(*) FROM fact GROUP BY 1",
    WARM, 0, 1},
  {"count", "SELECT count(*) FROM fact WHERE x>=?", WARM, 5000, 1},
  {"equality", "SELECT count(*) FROM fact WHERE x=?", WARM, 71, 1},
  {"nullable", "SELECT sum(n) FROM fact WHERE x<?", WARM, 5000, 1},
  {"unfiltered", "SELECT sum(y) FROM fact NOT INDEXED", WARM, 0, 1},
  {"selective", QSUM, WARM, 10, 1},
  {"index_broad", "SELECT sum(y) FROM fact WHERE z<?", WARM, 5000, 1},
  {"index_narrow", "SELECT sum(y) FROM fact WHERE z<?", WARM, 10, 1},
  {"primary_key", "SELECT y FROM fact WHERE rowid=?", WARM, 1, 1000},
  {"group_by", "SELECT x%16,sum(y) FROM fact GROUP BY 1 ORDER BY 1",
    WARM, 0, 1},
  {"join", "SELECT sum(y*weight) FROM fact JOIN dim ON id=x%100",
    WARM, 0, 1},
  {"expression", "SELECT sum(y+1) FROM fact WHERE x<?", WARM, 5000, 1},
  {"late_fallback", "SELECT sum(mixed) FROM fact", BUILD, 0, 1},
  {"known_fallback", "SELECT sum(mixed) FROM fact", WARM, 0, 1},
  {"updates", "UPDATE fact SET n=n+1 WHERE rowid=?", WRITE, 1, 1000},
  {"pressure", QSUM, PRESSURE, 5000, 5},
  {"budget", QSUM, BUDGET, 5000, 2},
  {"small_auto", QSUM, AUTO, 5000, 2000},
  {"small_warm", QSUM, WARM, 5000, 2000}
};

/*
** For the wide fixture, each two letters specify a filter and a SUM
** column. Statements before the bar prime the cache outside the timer.
** Each trial starts its own transaction with an empty column cache.
*/
static const Work overlap[] = {
  {"single",       "|xx",           SHARING, 5000, 1},
  {"cold_pair",    "|xy",           SHARING, 5000, 1},
  {"warm_pair",    "xy|xy",         SHARING, 5000, 1},
  {"partial",      "xy|xz",         SHARING, 5000, 1},
  {"overlap",      "|xyxzxw",       SHARING, 5000, 3},
  {"disjoint",     "|xyzwabcd",     SHARING, 5000, 4},
  {"reverse",      "xy|yx",         SHARING, 5000, 1},
  {"unseen",       "xyxw|yw",       SHARING, 5000, 1},
  {"six_cold",     "|xyxzxwyzywzw", SHARING, 5000, 6},
  {"six_primed",   "xyxzxw|xyxzxwyzywzw", SHARING, 5000, 6},
  {"null_unseen",  "xnxy|ny",       SHARING, 5000, 1},
  {"real_unseen",  "xrxy|yr",       SHARING, 5000, 1},
  {"warm_null",    "xn|xn",         SHARING, 5000, 1},
  {"warm_mixed",   "xr|xr",         SHARING, 5000, 1}
};

/* Each call pays the entire initial scan and any decoding. The
** create-layout fixture has seven dense integers, two nullable
** integers, a REAL and padding. The last dense integer is c. */
static const Work loads[] = {
  {"first_pair", "SELECT sum(y) FROM fact WHERE x<?", BUILD, 5000, 1},
  {"single",     "SELECT sum(x) FROM fact WHERE x<?", BUILD, 5000, 1},
  {"late_pair",  "SELECT sum(c) FROM fact WHERE b<?", BUILD, 5000, 1},
  {"late_count", "SELECT count(*) FROM fact WHERE c<?", BUILD, 5000, 1},
  {"nullable",   "SELECT sum(n) FROM fact WHERE x<?", BUILD, 5000, 1},
  {"sparse",     "SELECT sum(d) FROM fact WHERE x<?", BUILD, 5000, 1},
  {"mixed",      "SELECT sum(r) FROM fact WHERE x<?", BUILD, 5000, 1},
  {"stream",     "SELECT sum(y) FROM fact WHERE x<?", AUTO, 5000, 1}
};

static int preparePairs(sqlite3_stmt **ap, const char *z){
  int n = 0;
  while( *z && *z!='|' ){
    char sql[100];
    check(n<8 && z[1]!=0,"invalid projection list");
    sqlite3_snprintf(sizeof(sql),sql,
        "SELECT sum(%c) FROM fact NOT INDEXED WHERE %c<?",z[1],z[0]);
    ap[n++] = prepare(sql);
    z += 2;
  }
  return n;
}

/* Include binding, execution, consuming all rows, and reset. Hash each
** result and its storage class. Include all 64 bits of a REAL. */
static u64 run(const Work *w, sqlite3_stmt **ap, int trial){
  int j;
  u64 hash = 0;
  for(j=0; j<w->repeat; j++){
    int rc;
    sqlite3_stmt *p;
    if( w->kind==PRESSURE || w->kind==BUDGET || w->kind==SHARING ){
      p = ap[j];
    }else{
      p = ap[ap[1] ? j%3 : 0];
    }
    if( w->bound ){
      int v = w->bound+(trial+3*j)%9-4;
      if( w->repeat==1000 ) v = 1+(j*7919+trial*179)%nRow;
      OK(sqlite3_bind_int(p,1,v));
    }
    while( (rc=sqlite3_step(p))==SQLITE_ROW ){
      int k;
      for(k=0; k<sqlite3_column_count(p); k++){
        int t = sqlite3_column_type(p,k);
        u64 bits;
        if( t==SQLITE_FLOAT ){
          double r = sqlite3_column_double(p,k);
          memcpy(&bits,&r,sizeof(bits));
        }else{
          check(t==SQLITE_INTEGER || t==SQLITE_NULL,"unexpected result");
          bits = (u64)sqlite3_column_int64(p,k);
        }
        hash = hash*1000003 + 37*bits + t;
      }
    }
    check(rc==SQLITE_DONE,w->zName);
    if( w->kind==WRITE ) hash += sqlite3_changes(db);
    OK(sqlite3_reset(p));
  }
  return hash;
}

/* Read counters using a fresh statement, outside the timed region. */
typedef struct Metrics Metrics;
struct Metrics {
  int a[39];
  int nMiss;
  char zKernel[16];
  char zDecision[16];
};

static void stats(Metrics *m){
  sqlite3_stmt *p = prepare("PRAGMA column_scan_stats");
  int i, high;
  memset(m,0,sizeof(*m));
  OK(sqlite3_db_status(db,SQLITE_DBSTATUS_CACHE_MISS,&m->nMiss,&high,0));
  if( sqlite3_step(p)==SQLITE_ROW ){
    for(i=0; i<sqlite3_column_count(p) && i<39; i++){
      if( i==6 || i==17 ){
        const unsigned char *z = sqlite3_column_text(p,i);
        if( z ) sqlite3_snprintf(16,i==6 ? m->zKernel : m->zDecision,"%s",z);
      }else{
        m->a[i] = sqlite3_column_int(p,i);
      }
    }
  }
  OK(sqlite3_finalize(p));
}

/* Fill four slots before a one-off fifth projection, or prime one small
** projection before trying a second one that exceeds the byte limit. */
static void prime(const Work *w){
  execSql("BEGIN;SELECT sum(y) FROM fact WHERE x<5000");
  if( w->kind==PRESSURE ){
    execSql("SELECT sum(n) FROM fact WHERE x<5000;"
            "SELECT count(*) FROM fact WHERE x<5000;"
            "SELECT sum(r) FROM fact WHERE x<5000");
  }
}
static void report(
  const Work *w, const char *mode, int i, int step, double ms, u64 hash,
  Metrics *prev, Metrics *cur
){
  int j;
  printf("%s,%d,%s,%d,%d,%.6f,%llu",mode,nRow,w->zName,i,w->repeat,
         ms,(unsigned long long)hash);
  for(j=0; j<4; j++) printf(",%d",cur->a[j]-prev->a[j]);
  printf(",%d,%d",cur->a[4],cur->a[8]-prev->a[8]);
  for(j=11; j<=16; j++) printf(",%d",cur->a[j]-prev->a[j]);
  printf(",%s,%d,%s,%d,%d",cur->zDecision,cur->a[18],cur->zKernel,
         cur->a[19],cur->a[20]);
  for(j=21; j<24; j++) printf(",%d",cur->a[j]-prev->a[j]);
  printf(",%d,%d",cur->a[7],prev->a[4]);
  for(j=24; j<28; j++) printf(",%d",cur->a[j]-prev->a[j]);
  for(j=28; j<31; j++) printf(",%d",cur->a[j]);
  for(j=31; j<33; j++) printf(",%d",cur->a[j]-prev->a[j]);
  for(j=33; j<39; j++) printf(",%d",cur->a[j]);
  printf(",%d,%d\n",step,cur->nMiss-prev->nMiss);
}

/* Record individual scans so the cost of promotion stays visible. Each
** transaction starts with no retained columns. Change the bound on every
** numeric execution to ensure that cached inputs remain reusable. */
static void traceQueries(
  const char *mode, int trials, Work w, sqlite3_stmt **ap,
  int count, int n, const int *runs
){
  int i, j;
  for(i=1; i<=trials; i++){
    Metrics prev, cur;
    int iRun = 0;
    int end = runs ? runs[0] : 0;
    execSql("BEGIN");
    stats(&prev);
    for(j=0; j<n; j++){
      sqlite3_stmt *one[2] = {0};
      double t;
      u64 hash;
      /* The changing workload visits six other pairs between two runs
      ** of 48 repeated queries. Both transitions are timed. */
      int k = count==1 || j<48 ? 0 : j<54 ? j-47 : 7;
      if( runs ){
        if( j==end ) end += runs[++iRun];
        k = iRun%2;
      }
      if( strcmp(w.zName,"selectivity")==0 ){
        static const int bounds[] = {100,5000,9900};
        w.bound = bounds[j%3];
      }
      check(k<count,"invalid layout sequence");
      one[0] = ap[k];
      t = nowMs();
      hash = run(&w,one,i+3*j);
      t = nowMs()-t;
      stats(&cur);
      report(&w,mode,i,j+1,t,hash,&prev,&cur);
      prev = cur;
    }
    execSql("COMMIT");
    fflush(stdout);
  }
}

static void traceLayout(
  const char *mode, int trials, const char *name, const char *pairs,
  int n, const int *runs
){
  sqlite3_stmt *ap[8] = {0};
  Work w = {0,0,BUILD,5000,1};
  int i;
  int count;
  w.zName = name;
  if( runs ){
    for(i=0; runs[i]; i++) n += runs[i];
  }
  if( pairs ){
    count = preparePairs(ap,pairs);
  }else{
    ap[0] = prepare("SELECT x%16,sum(y) FROM fact GROUP BY 1 ORDER BY 1");
    w.bound = 0;
    count = 1;
  }
  traceQueries(mode,trials,w,ap,count,n,runs);
  for(i=0; i<count; i++) OK(sqlite3_finalize(ap[i]));
}

/* Use the same numeric inputs and statement timer across kernels.
** Include the initial fill, any conversion and the following hits. */
static void traceKernels(const char *mode, int trials){
  static const Work aReal[] = {
    {"mixed",    "SELECT sum(r) FROM fact WHERE x<?", BUILD, 5000, 1},
    {"low",      "SELECT sum(r) FROM fact WHERE r<?", BUILD, 14, 1},
    {"half",     "SELECT sum(r) FROM fact WHERE r<?", BUILD, 714, 1},
    {"high",     "SELECT sum(r) FROM fact WHERE r<?", BUILD, 1414, 1},
    {"nullable", "SELECT sum(r) FROM fact WHERE n<?", BUILD, 5000, 1},
    {"intsum",   "SELECT sum(y) FROM fact WHERE r<?", BUILD, 714, 1},
    {"realcnt",  "SELECT count(*) FROM fact WHERE r>=?", BUILD, 714, 1},
    {"fullsum",  "SELECT sum(r) FROM fact", BUILD, 0, 1}
  };
  static const int aMod[] = {1,2,4,8,9,16,32};
  int i, j;
  for(i=0; i<(int)(sizeof(aReal)/sizeof(aReal[0])); i++){
    sqlite3_stmt *p = prepare(aReal[i].zSql);
    traceQueries(mode,trials,aReal[i],&p,1,32,0);
    OK(sqlite3_finalize(p));
  }
  for(i=0; i<(int)(sizeof(aMod)/sizeof(aMod[0])); i++){
    for(j=0; j<2; j++){
      char sql[100], name[24];
      Work w = {name,sql,BUILD,0,1};
      sqlite3_stmt *p;
      sqlite3_snprintf(sizeof(name),name,"group_%s_%d",
                       j ? "count" : "sum",aMod[i]);
      sqlite3_snprintf(sizeof(sql),sql,
          "SELECT x%%%d,%s FROM fact GROUP BY 1 ORDER BY 1",
          aMod[i],j ? "count(*)" : "sum(y)");
      p = prepare(sql);
      traceQueries(mode,trials,w,&p,1,32,0);
      OK(sqlite3_finalize(p));
    }
  }
}

static void measure(const Work *w, const char *mode, int trials, int refill){
  sqlite3_stmt *p[8] = {0};
  sqlite3_stmt *before[8] = {0};
  Work prep = *w;
  int i;
  Metrics prev, cur;
  int primed = w->kind==PRESSURE || w->kind==BUDGET;
  int warm = w->kind==WARM || w->kind==ALTWARM;
  int series = w->kind==SERIES || w->kind==ALTERNATE;
  if( w->kind==SHARING ){
    const char *z = strchr(w->zSql,'|');
    prep.repeat = preparePairs(before,w->zSql);
    check(z && preparePairs(p,z+1)==w->repeat,"invalid workload");
  }else{
    p[0] = prepare(w->zSql);
  }
  if( w->kind==ALTERNATE || w->kind==ALTWARM ){
    p[1] = prepare("SELECT sum(n) FROM fact WHERE x<?");
    p[2] = prepare("SELECT count(*) FROM fact WHERE x<?");
  }
  if( primed ){
    p[1] = p[0];
    if( w->kind==PRESSURE ){
      p[0] = prepare("SELECT sum(x) FROM fact WHERE y<?");
      p[2] = prepare("SELECT sum(n) FROM fact WHERE x<?");
      p[3] = prepare("SELECT count(*) FROM fact WHERE x<?");
      p[4] = prepare("SELECT sum(r) FROM fact WHERE x<?");
    }else{
      p[0] = prepare("SELECT sum(r) FROM fact WHERE x<?");
    }
  }
  if( warm ) execSql("BEGIN");
  if( w->kind!=WRITE ) run(w,p,0);
  for(i=1; i<=trials; i++){
    u64 hash;
    double ms;
    /* This clears SQLite's own pager, leaving the OS file cache alone. */
    if( refill ) OK(sqlite3_db_release_memory(db));
    if( w->kind==BUILD || w->kind==WRITE ) execSql("BEGIN");
    if( w->kind==REUSE ) execSql("PRAGMA column_scan_reuse=ON");
    if( primed ) prime(w);
    if( w->kind==SHARING ){
      execSql("BEGIN");
      run(&prep,before,i);
    }
    stats(&prev);
    ms = nowMs();
    if( series ) execSql("BEGIN");
    hash = run(w,p,i);
    if( series ) execSql("COMMIT");
    ms = nowMs()-ms;
    stats(&cur);
    if( primed || w->kind==SHARING ) execSql("COMMIT");
    if( w->kind==REUSE ) execSql("PRAGMA column_scan_reuse=OFF");
    if( w->kind==BUILD ) execSql("COMMIT");
    if( w->kind==WRITE ) execSql("ROLLBACK");
    report(w,mode,i,0,ms,hash,&prev,&cur);
  }
  if( warm ) execSql("COMMIT");
  for(i=0; i<8; i++){
    OK(sqlite3_finalize(p[i]));
    OK(sqlite3_finalize(before[i]));
  }
  fflush(stdout);
}

int main(int argc, char **argv){
  int i, trials;
  const char *mode;
  sqlite3_stmt *p;
  if( argc!=4 && argc!=5 ){
    fprintf(stderr,"Usage: %s DB create|create-wide|create-layout ROWS"
                   " | DB "
                   "stock|off|on|adaptive|shared|auto|cost TRIALS"
                   " [short|extra|tiny|budget|scans|sharing|layout|"
                   "groups|history|kernels|filters|loads|refill]"
                   "\n",argv[0]);
    return 1;
  }
  mode = argv[2];
  if( strcmp(mode,"create")==0 || strcmp(mode,"create-wide")==0
   || strcmp(mode,"create-layout")==0
  ){
    FILE *in = fopen(argv[1],"rb");
    check(!in,"choose a new database file");
    nRow = atoi(argv[3]);
    check(nRow>=1 && nRow<=10000000,"row count");
    OK(sqlite3_open(argv[1],&db));
    populate(strcmp(mode,"create-layout")==0 ? 2 :
             strcmp(mode,"create-wide")==0);
    OK(sqlite3_close(db));
    return 0;
  }
  trials = atoi(argv[3]);
  check(trials>0 && trials<=100,"trial count");
  OK(sqlite3_open_v2(argv[1],&db,SQLITE_OPEN_READWRITE,0));
  execSql("PRAGMA cache_size=-1200000; PRAGMA mmap_size=0;"
          "PRAGMA temp_store=MEMORY");
  if( strcmp(mode,"shared")==0 ){
    execSql("PRAGMA column_scan_shared=ON");
    p = prepare("PRAGMA column_scan_shared");
    check(sqlite3_step(p)==SQLITE_ROW && sqlite3_column_int(p,0)==1,
          "shared columns unavailable");
    OK(sqlite3_finalize(p));
  }
  if( strcmp(mode,"cost")==0 ){
    execSql("PRAGMA column_scan_cost_aware=ON");
    p = prepare("PRAGMA column_scan_cost_aware");
    check(sqlite3_step(p)==SQLITE_ROW && sqlite3_column_int(p,0)==1,
          "cost-aware selection unavailable");
    OK(sqlite3_finalize(p));
  }
  if( strcmp(mode,"auto")==0 || strcmp(mode,"cost")==0 ){
    execSql("PRAGMA column_scan_auto_layout=ON");
    p = prepare("PRAGMA column_scan_auto_layout");
    check(sqlite3_step(p)==SQLITE_ROW && sqlite3_column_int(p,0)==1,
          "automatic layout selection unavailable");
    OK(sqlite3_finalize(p));
  }
  if( strcmp(mode,"adaptive")==0 || strcmp(mode,"shared")==0
   || strcmp(mode,"auto")==0 || strcmp(mode,"cost")==0
  ){
    execSql("PRAGMA column_scan=ON;PRAGMA column_scan_adaptive=ON");
    p = prepare("PRAGMA column_scan_adaptive");
    check(sqlite3_step(p)==SQLITE_ROW && sqlite3_column_int(p,0)==1,
          "adaptive planning unavailable");
    OK(sqlite3_finalize(p));
  }else if( strcmp(mode,"on")==0 ){
    execSql("PRAGMA column_scan=ON");
  }else{
    check(strcmp(mode,"off")==0 || strcmp(mode,"stock")==0,"unknown mode");
  }
  p = prepare("PRAGMA column_scan");
  if( strcmp(mode,"stock")==0 ){
    check(sqlite3_step(p)==SQLITE_DONE,"expected stock SQLite");
  }else{
    check(sqlite3_step(p)==SQLITE_ROW
          && sqlite3_column_int(p,0)==(strcmp(mode,"off")!=0),
          "incorrect column_scan setting");
  }
  OK(sqlite3_finalize(p));
  p = prepare("SELECT count(*) FROM fact NOT INDEXED");
  check(sqlite3_step(p)==SQLITE_ROW,"count rows");
  nRow = sqlite3_column_int(p,0);
  OK(sqlite3_finalize(p));
  fprintf(stderr,"%s %s\n",mode,sqlite3_sourceid());
  puts("mode,rows,workload,trial,calls,ms,checksum,builds,hits,streams,"
       "fallbacks,bytes,evictions,bypasses,probes,rejections,budget_streams,"
       "deferred,calibrations,decision,estimated_rows,kernel,avx2_ns,"
       "avx512_ns,column_builds,column_reuses,partial_hits,entries,"
       "bytes_before,promotions,compact_hits,demotions,promotion_skips,"
       "compact_bytes,shared_ns,compact_ns,cost_checks,"
       "cost_rejects,sample_blocks,copy_ns,saving_ns,break_even,forecast,"
       "prior_hits,step,pager_misses");
  if( argc==5
   && (strcmp(argv[4],"layout")==0 || strcmp(argv[4],"groups")==0
    || strcmp(argv[4],"history")==0 || strcmp(argv[4],"kernels")==0
    || strcmp(argv[4],"filters")==0)
  ){
    execSql("SELECT sum(x+0) FROM fact NOT INDEXED");
    if( strcmp(argv[4],"history")==0 ){
      /* Separate sparse runs with three scans of a dense pair. The
      ** first sparse scan fills the cache and does not count as a hit. */
      static const int burst[] = {10,3,9,3,9,3,9,3,9,3,9,3,9,3,9,3,0};
      static const int steady[] = {65,3,64,3,64,0};
      static const int drift[] = {10,3,72,3,12,3,64,0};
      traceLayout(mode,trials,"bursts","xdxy",0,burst);
      traceLayout(mode,trials,"steady","xdxy",0,steady);
      traceLayout(mode,trials,"drift","xdxy",0,drift);
      traceLayout(mode,trials,"selectivity","xn",96,0);
    }else if( strcmp(argv[4],"kernels")==0 ){
      traceKernels(mode,trials);
    }else if( strcmp(argv[4],"filters")==0 ){
      /* Change the first threshold on every execution. Spread the rest
      ** across the input range so summaries rarely resolve a filter. */
      static const int widths[] = {2,4,8,9,16,17,32};
      for(i=0; i<(int)(sizeof(widths)/sizeof(widths[0])); i++){
        int n = widths[i];
        char name[24];
        Work w = {name,0,BUILD,5000,1};
        sqlite3_str *s = sqlite3_str_new(db);
        char *sql;
        int j;
        sqlite3_snprintf(sizeof(name),name,"filters_%d",n);
        sqlite3_str_appendall(s,"SELECT sum(y) FILTER (WHERE x<?)");
        for(j=1; j<n; j++){
          sqlite3_str_appendf(s,",sum(y) FILTER (WHERE x<%d)",j*10000/n);
        }
        sqlite3_str_appendall(s," FROM fact");
        sql = sqlite3_str_finish(s);
        check(sql!=0,"out of memory");
        w.zSql = sql;
        p = prepare(sql);
        traceQueries(mode,trials,w,&p,1,128,0);
        OK(sqlite3_finalize(p));
        sqlite3_free(sql);
      }
    }else if( strcmp(argv[4],"groups")==0 ){
      traceLayout(mode,trials,"grouped",0,48,0);
    }else{
      traceLayout(mode,trials,"dense","xy",96,0);
      traceLayout(mode,trials,"nullable","xn",96,0);
      traceLayout(mode,trials,"sparse","xd",96,0);
      traceLayout(mode,trials,"mixed","xr",48,0);
      traceLayout(mode,trials,"changing","xdxyxzxwyzywzwxn",102,0);
    }
    OK(sqlite3_close(db));
    return 0;
  }
  if( argc==5
   && (strcmp(argv[4],"loads")==0 || strcmp(argv[4],"refill")==0)
  ){
    int refill = strcmp(argv[4],"refill")==0;
    for(i=0; i<(int)(sizeof(loads)/sizeof(Work)); i++){
      measure(&loads[i],mode,trials,refill);
    }
    OK(sqlite3_close(db));
    return 0;
  }
  if( argc==5 && strcmp(argv[4],"sharing")==0 ){
    for(i=0; i<(int)(sizeof(overlap)/sizeof(Work)); i++){
      measure(&overlap[i],mode,trials,0);
    }
    OK(sqlite3_close(db));
    return 0;
  }
  for(i=0; i<(int)(sizeof(workloads)/sizeof(Work)); i++){
    const char *z = argc==5 ? argv[4] : "";
    const Work *w = &workloads[i];
    if( (strncmp(w->zName,"small_",6)==0)!=(strcmp(z,"tiny")==0) ){
      continue;
    }
    if( (w->kind==BUDGET)!=(strcmp(z,"budget")==0) ) continue;
    if( strcmp(z,"scans")==0 && strncmp(w->zName,"group_",6)==0 ){
      continue;
    }
    if( strcmp(z,"short")==0 && i>3 ) break;
    if( strcmp(z,"extra")==0
     && (i<4 || (i>13 && strcmp(workloads[i].zName,"group_by")!=0))
    ) continue;
    measure(w,mode,trials,0);
  }
  OK(sqlite3_close(db));
  return 0;
}
