/*
** The author disclaims copyright to this source code.  In place of
** a legal notice, here is a blessing:
**
**    May you do good and not evil.
**    May you find forgiveness for yourself and forgive others.
**    May you share freely, never taking more than you give.
**
*************************************************************************
** Adversarial rowid search benchmarks. See doc/rowidbench.md.
** Only the public SQLite API is required. All tables are in memory.
*/
#define _POSIX_C_SOURCE 200809L
#include "sqlite3.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef sqlite3_int64 i64;
typedef sqlite3_uint64 u64;
#define N 16384
static sqlite3 *db;
static i64 aKey[N];
static int aOrder[N], aCount[2][N];
static uint32_t seed;

static void check(int ok, const char *z){
  if( !ok ){
    fprintf(stderr, "%s (%s)\n", z, db ? sqlite3_errmsg(db) : "open");
    exit(1);
  }
}
#define OK(x) check((x)==SQLITE_OK, #x)
static void run(const char *z){
  check(sqlite3_exec(db,z,0,0,0)==SQLITE_OK, z);
}
static sqlite3_stmt *prepare(const char *z){
  sqlite3_stmt *p;
  check(sqlite3_prepare_v2(db,z,-1,&p,0)==SQLITE_OK, z);
  return p;
}
static int scalar(const char *z){
  sqlite3_stmt *p = prepare(z);
  int v;
  check(sqlite3_step(p)==SQLITE_ROW, z);
  v = sqlite3_column_int(p,0);
  OK(sqlite3_finalize(p));
  return v;
}
static u64 now(void){
  struct timespec t;
  check(clock_gettime(CLOCK_MONOTONIC,&t)==0, "clock_gettime");
  return (u64)t.tv_sec*1000000000 + t.tv_nsec;
}
static uint32_t random32(void){
  seed ^= seed<<13;
  seed ^= seed>>17;
  seed ^= seed<<5;
  return seed;
}
static int hits(void){
  int n, hi;
  OK(sqlite3_db_status(db,SQLITE_DBSTATUS_CACHE_HIT,&n,&hi,1));
  return n;
}

#define IS(z) (strcmp(zCase,z)==0)
static void keys(const char *zCase){
  int i;
  i64 value = 0;
  for(i=0; i<N; i++){
    i64 x = i+1;
    if( IS("step17") || IS("in17") || IS("write17") ) x = i*17+1;
    if( IS("step257") ) x = i*257+1;
    if( IS("aliases") ) x = ((i64)i-N/2)*4294967296LL+1;
    if( IS("negative") ) x = INT64_MIN+i;
    if( IS("seam") ) x = 4294967296LL-N/2+i;
    if( IS("curve") ) x = i*(i+1)/2;
    if( IS("holes") ) x = i/5*8 + i%5;
    if( IS("jitter") || IS("write_jitter") ) x = value + 1 + random32()%97;
    if( IS("skew") || IS("write_skew") ){
      if( i<N/32 ) x = INT64_MIN+i;
      if( i>=N-N/32 ) x = INT64_MAX-(N-1-i);
    }
    if( IS("bands") ) x = ((i64)(i/1024)<<44) + i%1024;
    if( IS("miss") || IS("mixed") ) x = 2*i+1;
    check(i==0 || x>value, "key order");
    aKey[i] = value = x;
    aOrder[i] = i;
  }
  for(i=N-1; i>0; i--){
    int j = random32()%(i+1);
    int tmp = aOrder[i];
    aOrder[i] = aOrder[j];
    aOrder[j] = tmp;
  }
  for(i=0; i<N; i++){
    if( IS("hot") ) aOrder[i] %= 32;
    if( IS("edges") ) aOrder[i] = i%2 ? N-1 : 0;
    if( IS("forward") ) aOrder[i] = i;
    if( IS("reverse") ) aOrder[i] = N-1-i;
  }
}

static void populate(const char *zCase, int nTab){
  sqlite3_stmt *p;
  int i, n;
  run("BEGIN");
  run(IS("without") ?
      "CREATE TABLE t(k INTEGER PRIMARY KEY,v,p) WITHOUT ROWID" :
      "CREATE TABLE t(k INTEGER PRIMARY KEY,v,p)");
  if( nTab==2 ){
    /* Allocate roots 2 and 6 for a direct-map collision, or 2 and 3. */
    if( IS("collide") || IS("pairs") ){
      run("CREATE TABLE a(x);CREATE TABLE b(x);CREATE TABLE c(x)");
    }
    run("CREATE TABLE u(k INTEGER PRIMARY KEY,v,p)");
    n = scalar("SELECT rootpage FROM sqlite_schema WHERE name='u'");
    check(n==(IS("alternate") ? 3 : 6), "unexpected root");
  }
  p = prepare("INSERT INTO t VALUES(?1,?2,zeroblob(?3))");
  for(i=0; i<N; i++){
    n = IS("variable") ? (i/128%2 ? 112 : 8) : 32;
    OK(sqlite3_bind_int64(p,1,aKey[i]));
    OK(sqlite3_bind_int(p,2,1000+i));
    OK(sqlite3_bind_int(p,3,n));
    check(sqlite3_step(p)==SQLITE_DONE, "insert");
    OK(sqlite3_reset(p));
  }
  OK(sqlite3_finalize(p));
  if( nTab==2 ) run("INSERT INTO u SELECT * FROM t");
  run("COMMIT");
}

static void verify(int nTab){
  int i, j;
  for(j=0; j<nTab; j++){
    sqlite3_stmt *p = prepare(j ? "SELECT k,v FROM u ORDER BY k"
                                : "SELECT k,v FROM t ORDER BY k");
    for(i=0; i<N; i++){
      check(sqlite3_step(p)==SQLITE_ROW
         && sqlite3_column_int64(p,0)==aKey[i]
         && sqlite3_column_int(p,1)==1000+i+aCount[j][i], "final row");
    }
    check(sqlite3_step(p)==SQLITE_DONE, "extra row");
    OK(sqlite3_finalize(p));
  }
  check(scalar("SELECT count(*) FROM pragma_integrity_check"
               " WHERE integrity_check!='ok'")==0, "integrity_check");
}

/* Optional separate call-count build. Never enabled for elapsed times. */
#ifdef ROWIDBENCH_TRACE
extern u64 nProbe[4];
#else
static u64 nProbe[4];
#endif

int main(int argc, char **argv){
  const char *zCase;
  sqlite3_stmt *stmt[2];
  int i, j, pass, nTab, isWrite, stride, pg, nOps;
  int allMiss, mixed, batch;
  check(argc==4, "usage: rowidbench CASE SEED stock|off|on");
  zCase = argv[1];
  seed = (uint32_t)strtoul(argv[2],0,10) + 12345;
  keys(zCase);
  allMiss = IS("miss");
  mixed = IS("mixed");
  batch = IS("pairs");
  pg = IS("tiny") ? 512 : IS("large") ? 65536 : 4096;
  nTab = IS("alternate") || IS("collide") || IS("pairs") ? 2 : 1;
  stride = IS("in1") ? 1 : IS("in3") || IS("in17") ? 3 : IS("in31") ? 31 : 0;
  isWrite = stride || strncmp(zCase,"write",5)==0;
  nOps = stride ? (N+stride-1)/stride : N;
  OK(sqlite3_open(":memory:",&db));
  if( pg==512 ) run("PRAGMA page_size=512");
  if( pg==65536 ) run("PRAGMA page_size=65536");
  check(scalar("PRAGMA page_size")==pg, "page size");
  populate(zCase,nTab);
  if( stride ){
    sqlite3_stmt *p;
    run("CREATE TABLE ids(k INTEGER PRIMARY KEY);BEGIN");
    p = prepare("INSERT INTO ids VALUES(?1)");
    for(i=0; i<N; i+=stride){
      OK(sqlite3_bind_int64(p,1,aKey[i]));
      check(sqlite3_step(p)==SQLITE_DONE,"insert id");
      OK(sqlite3_reset(p));
    }
    OK(sqlite3_finalize(p));
    run("COMMIT");
  }
  if( strcmp(argv[3],"stock")!=0 ){
    int on = strcmp(argv[3],"on")==0;
    check(on || strcmp(argv[3],"off")==0, "mode");
    run(on ? "PRAGMA column_scan=ON" : "PRAGMA column_scan=OFF");
    check(scalar("PRAGMA column_scan")==on, "column_scan unavailable");
  }
  stmt[0] = prepare(stride ? "UPDATE t SET v=v+1 WHERE k IN (SELECT k FROM ids)"
                : isWrite ? "UPDATE t SET v=v+1 WHERE k=?1"
                : "SELECT v FROM t WHERE k=?1");
  if( nTab==2 ) stmt[1] = prepare("SELECT v FROM u WHERE k=?1");
  for(pass=1; pass<=2; pass++){
    int steps = 0, changes = sqlite3_total_changes(db);
    int nHit;
    u64 start, elapsed, digest = 0;
    hits();
    memset(nProbe,0,sizeof(nProbe));
    start = now();
    run(isWrite ? "BEGIN IMMEDIATE" : "BEGIN");
    if( stride ){
      check(sqlite3_step(stmt[0])==SQLITE_DONE, "bulk update");
      OK(sqlite3_reset(stmt[0]));
    }else{
      for(i=0; i<N; i++){
        int k = aOrder[i];
        int miss = allMiss || (mixed && (i&1));
        sqlite3_stmt *p = stmt[nTab==1 ? 0 : batch ? (i/2)&1 : i&1];
        OK(sqlite3_bind_int64(p,1,aKey[k]+miss));
        if( !isWrite && !miss ){
          check(sqlite3_step(p)==SQLITE_ROW, "point read");
          check(sqlite3_column_int(p,0)==1000+k,"read value");
          digest = digest*33 + (unsigned)k;
        }
        check(sqlite3_step(p)==SQLITE_DONE, "point seek");
        OK(sqlite3_reset(p));
      }
    }
    run("COMMIT");
    elapsed = now()-start;
    nHit = hits();
    changes = sqlite3_total_changes(db)-changes;
    check(changes==(isWrite ? nOps : 0), "changes");
    for(j=0; j<nTab; j++){
      steps += sqlite3_stmt_status(stmt[j],SQLITE_STMTSTATUS_VM_STEP,1);
    }
    if( isWrite ){
      for(i=0; i<N; i+=stride ? stride : 1) aCount[0][i]++;
    }
    printf("%d,%d,%llu,%d,%d,%d,%llu,%llu,%llu,%llu,%llu\n",
           pass,nOps,(unsigned long long)elapsed,nHit,steps,changes,
           (unsigned long long)digest,(unsigned long long)nProbe[0],
           (unsigned long long)nProbe[1],(unsigned long long)nProbe[2],
           (unsigned long long)nProbe[3]);
  }
  for(i=0; i<nTab; i++) OK(sqlite3_finalize(stmt[i]));
  verify(nTab);
  OK(sqlite3_close(db));
  return 0;
}
