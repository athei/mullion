#import <Foundation/Foundation.h>
#include <os/lock.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/time.h>
#include "sqlite3.h"
#include "airconv_salt.h"
#define WINEMETAL_API
#include "../winemetal_thunks.h"

// a process has one Objective-C class of a name, and DXMT's bridge has these two as well
__attribute__((objc_runtime_name("MullionCacheReader")))
@interface CacheReader : NSObject
- (instancetype)initWithPath:(NSString *)path version:(uint64_t)version;
- (dispatch_data_t)get:(NSData *)key NS_RETURNS_RETAINED;
@end

__attribute__((objc_runtime_name("MullionCacheWriter")))
@interface CacheWriter : NSObject
- (instancetype)initWithPath:(NSString *)path version:(uint64_t)version;
- (void)set:(NSData *)key value:(dispatch_data_t)value;
@end

// the writes of one store that have not taken effect yet (writes()), the last one of each key: a lookup looks here
// before it asks SQLite, so it finds what this process stored however late the write runs. the store's readers and
// writers share it, those of Direct3D 11 and 12 among them
@interface QueuedWrites : NSObject
+ (instancetype)ofStore:(NSString *)path;
// a write is an array of its key and its value, or NSNull for a removal
- (void)add:(NSArray *)write;
- (void)remove:(NSArray *)write;
// whether a write of the key is queued. `value` is then what it stores, retained, or nil for a removal
- (bool)find:(NSData *)key value:(dispatch_data_t *)value;
@end

@interface QueuedWrites () {
  os_unfair_lock _lock;
  NSMutableDictionary<NSData *, NSArray *> *_last;
}
@end

@implementation QueuedWrites

+ (instancetype)ofStore:(NSString *)path {
  static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
  static NSMutableDictionary<NSString *, QueuedWrites *> *stores;
  os_unfair_lock_lock(&lock);
  if (!stores)
    stores = [[NSMutableDictionary alloc] init];
  QueuedWrites *queued = [stores objectForKey:path];
  if (!queued) {
    queued = [[QueuedWrites alloc] init];
    [stores setObject:queued forKey:path];
    [queued release];
  }
  os_unfair_lock_unlock(&lock);
  return queued;
}

- (instancetype)init {
  if ((self = [super init])) {
    _lock = OS_UNFAIR_LOCK_INIT;
    _last = [[NSMutableDictionary alloc] init];
  }
  return self;
}

- (void)add:(NSArray *)write {
  os_unfair_lock_lock(&_lock);
  [_last setObject:write forKey:[write objectAtIndex:0]];
  os_unfair_lock_unlock(&_lock);
}

- (void)remove:(NSArray *)write {
  os_unfair_lock_lock(&_lock);
  // a later write of the key stays
  if ([_last objectForKey:[write objectAtIndex:0]] == write)
    [_last removeObjectForKey:[write objectAtIndex:0]];
  os_unfair_lock_unlock(&_lock);
}

- (bool)find:(NSData *)key value:(dispatch_data_t *)value {
  os_unfair_lock_lock(&_lock);
  id queued = [[_last objectForKey:key] objectAtIndex:1];
  *value = queued == [NSNull null] ? nil : [queued retain];
  os_unfair_lock_unlock(&_lock);
  return queued != nil;
}

- (void)dealloc {
  [_last release];
  [super dealloc];
}

@end

// a connection to the store with the lookup prepared on it. connections are opened without SQLite's own mutexes, so
// each is used by one thread at a time
struct reader_connection {
  sqlite3 *db;
  sqlite3_stmt *stmt;
};

// how many connections a reader keeps open between lookups: those of more threads than that looking up at once are
// opened and closed around their lookups
enum { kReaderConnections = 8, kBusyTimeoutMs = 100 };

@interface CacheReader () {
  QueuedWrites *_queued;
  NSString *_dbPath;
  NSString *_sqlGet;
  // the connections no lookup is using. a lookup takes one, or opens another when all are taken, so the lookups of
  // different threads do not wait for each other
  os_unfair_lock _lock;
  struct reader_connection _idle[kReaderConnections];
  unsigned _idle_count;
}
@end

static bool
reader_open(NSString *path, NSString *sql, struct reader_connection *connection) {
  connection->db = NULL;
  connection->stmt = NULL;
  if (sqlite3_open_v2([path fileSystemRepresentation], &connection->db, SQLITE_OPEN_READONLY | SQLITE_OPEN_NOMUTEX, NULL) !=
      SQLITE_OK) {
    NSLog(@"[CacheReader] Failed to open DB: %s", sqlite3_errmsg(connection->db));
    sqlite3_close(connection->db);
    return false;
  }
  sqlite3_busy_timeout(connection->db, kBusyTimeoutMs);
  if (sqlite3_prepare_v2(connection->db, sql.UTF8String, -1, &connection->stmt, NULL) != SQLITE_OK) {
    NSLog(@"[CacheReader] Failed to prepare SELECT: %s", sqlite3_errmsg(connection->db));
    sqlite3_close(connection->db);
    return false;
  }
  return true;
}

static void
reader_close(struct reader_connection connection) {
  sqlite3_finalize(connection.stmt);
  sqlite3_close(connection.db);
}

NSString *
resolve_cache_dir(NSString *path, bool path_is_file) {
  if (![path hasPrefix:@"/"]) {
    char buf[PATH_MAX];
    size_t len = confstr(_CS_DARWIN_USER_CACHE_DIR, buf, sizeof(buf));

    if (!len) {
      return nil;
    }

    NSString *base = [NSString stringWithUTF8String:buf];
    path = [base stringByAppendingPathComponent:path];
  }
  [[NSFileManager defaultManager] createDirectoryAtPath:path_is_file ? [path stringByDeletingLastPathComponent] : path
                            withIntermediateDirectories:YES
                                             attributes:nil
                                                  error:nil];
  return path;
}

// what one converter version stored is a file of its own beside the name asked for: "shaders.db" at version 7 is
// "shaders.v7-<AIRCONV_SALT>.db". the salt, a hash of the sources of the airconv linked in here and of LLVM
// (airconv_salt.py), keeps apart what builds whose airconv differs at the same version stored
static NSString *
versioned(NSString *path, uint64_t version) {
  return [[[path stringByDeletingPathExtension] stringByAppendingFormat:@".v%llu-%s", version, AIRCONV_SALT]
      stringByAppendingPathExtension:path.pathExtension];
}

// the version a cache file's name gives right after its stem ("v130" of "shaders_400.v130-<salt>.db" after
// "shaders_400."), 0 for one from before versions (the stem's name itself). the salt after it is no part of it
static uint64_t
name_version(NSString *name, NSString *stem) {
  const char *rest = [name UTF8String] + [stem lengthOfBytesUsingEncoding:NSUTF8StringEncoding];
  return rest[0] == 'v' ? strtoull(rest + 1, NULL, 10) : 0;
}

// no version reads what another stored, so a store that kept each grew by a whole version's conversions at every new
// one: the files beside `stem` whose names start as its does and not as `kept`'s go, those of older versions and of
// another salt (or none) at this version, which only another Mach9 build reads in Mach9's own cache folder (CacheDir)
// and which nothing else would ever remove. a newer version's stay: two runtimes of different Mullions can share a
// game's cache (MetalSharp's FEX and x86_64 builds), and the older one would otherwise remove the newer one's at every
// switch between them. a process that still has one open keeps it until it ends. `archives`, when given, takes the
// numbers of `kept`'s archive files
static void
remove_other_versions(NSString *stem, NSString *kept, NSMutableData *archives) {
  NSString *directory = [stem stringByDeletingLastPathComponent];
  NSString *stem_name = [stem lastPathComponent], *kept_name = [kept lastPathComponent];
  uint64_t version = name_version(kept_name, stem_name);
  NSUInteger prefix = [kept_name lengthOfBytesUsingEncoding:NSUTF8StringEncoding];
  for (NSString *name in [[NSFileManager defaultManager] contentsOfDirectoryAtPath:directory error:nil]) {
    if ([name hasPrefix:kept_name]) {
      if (!archives)
        continue;
      const char *digits = name.UTF8String + prefix;
      if (*digits < '0' || *digits > '9' || (*digits == '0' && digits[1] != '.'))
        continue;
      char *end;
      errno = 0;
      uint64_t file = strtoull(digits, &end, 10);
      if (!errno && !strcmp(end, ".metallib"))
        [archives appendBytes:&file length:sizeof(file)];
    } else if ([name hasPrefix:stem_name] && name_version(name, stem_name) <= version) {
      unlink([[directory stringByAppendingPathComponent:name] fileSystemRepresentation]);
    }
  }
}

@implementation CacheReader

- (instancetype)initWithPath:(NSString *)path version:(uint64_t)version {
  if ((self = [super init])) {
    _lock = OS_UNFAIR_LOCK_INIT;
    NSString *dbPath = resolve_cache_dir(path, true);
    if (!dbPath) {
      NSLog(@"[CacheReader] Failed to resolve cache path");
      [self release];
      return nil;
    }
    _dbPath = [versioned(dbPath, version) copy];
    _queued = [[QueuedWrites ofStore:_dbPath] retain];
    _sqlGet = [[NSString alloc] initWithFormat:@"SELECT value FROM cache_%llu WHERE key = ?;", version];
    // the first connection tells whether the store can be read at all
    if (!reader_open(_dbPath, _sqlGet, &_idle[0])) {
      [self release];
      return nil;
    }
    _idle_count = 1;
  }
  return self;
}

- (dispatch_data_t)get:(NSData *)key NS_RETURNS_RETAINED {
  dispatch_data_t queued;
  if ([_queued find:key value:&queued])
    return queued;
  struct reader_connection connection;
  os_unfair_lock_lock(&_lock);
  bool taken = _idle_count > 0;
  if (taken)
    connection = _idle[--_idle_count];
  os_unfair_lock_unlock(&_lock);
  if (!taken && !reader_open(_dbPath, _sqlGet, &connection))
    return nil;

  int rc = sqlite3_bind_blob64(connection.stmt, 1, key.bytes, key.length, SQLITE_STATIC);
  if (rc == SQLITE_OK)
    rc = sqlite3_step(connection.stmt);
  dispatch_data_t result = nil;
  if (rc == SQLITE_ROW) {
    // the value is SQLite's until the statement is reset, and the caller keeps it for as long as the function made
    // of it lives: it is copied out, and the connection given back
    const void *blob = sqlite3_column_blob(connection.stmt, 0);
    if (!blob && sqlite3_errcode(connection.db) == SQLITE_NOMEM)
      rc = SQLITE_NOMEM;
    else if (!blob)
      result = dispatch_data_create("", 0, nil, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    else
      result = dispatch_data_create(blob, sqlite3_column_bytes(connection.stmt, 0), nil, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
  }
  if (rc != SQLITE_ROW && rc != SQLITE_DONE)
    NSLog(@"[CacheReader] Lookup failed (%d): %s", rc, sqlite3_errmsg(connection.db));
  // the reset ends the read, so the next lookup on the connection sees what was written since
  sqlite3_reset(connection.stmt);
  sqlite3_clear_bindings(connection.stmt);

  os_unfair_lock_lock(&_lock);
  bool kept = _idle_count < kReaderConnections;
  if (kept)
    _idle[_idle_count++] = connection;
  os_unfair_lock_unlock(&_lock);
  if (!kept)
    reader_close(connection);
  return result;
}

- (void)dealloc {
  for (unsigned i = 0; i < _idle_count; i++)
    reader_close(_idle[i]);
  [_queued release];
  [_dbPath release];
  [_sqlGet release];
  [super dealloc];
}

@end

@interface CacheWriter () {
  QueuedWrites *_queued;
  sqlite3 *_db;
  sqlite3_stmt *_stmt, *_delete_stmt, *_archive_stmt;
  uint64_t _version;
  int _lock_fd;
}
- (void)write:(NSData *)key value:(dispatch_data_t)value;
@end

static dispatch_queue_t write_queue;

// a process that ends in order writes what it still has queued; one that is killed loses that, and converts it again
static void
finish_writes(void) {
  dispatch_sync(write_queue, ^{
  });
}

// the queue every writer's writes go through, one after another in the order they were asked for, so that the thread
// that converted a shader does not wait for the store
static dispatch_queue_t
writes(void) {
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    write_queue = dispatch_queue_create(
        "mullion.shader-cache.writes", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0)
    );
    atexit(finish_writes);
  });
  return write_queue;
}

@implementation CacheWriter

- (instancetype)initWithPath:(NSString *)path version:(uint64_t)version {
  if ((self = [super init])) {
    _lock_fd = -1;
    _version = version;
    NSString *dbPath = resolve_cache_dir(path, true);
    if (!dbPath) {
      NSLog(@"[CacheReader] Failed to resolve cache path");
      [self release];
      return nil;
    }

    // those of the name itself among them: a store from before a version had its own
    remove_other_versions([[dbPath stringByDeletingPathExtension] stringByAppendingString:@"."],
                          versioned(dbPath, version), nil);
    dbPath = versioned(dbPath, version);
    _queued = [[QueuedWrites ofStore:dbPath] retain];
    NSString *lockPath = [dbPath stringByAppendingString:@"-lock"];
    _lock_fd = open([lockPath fileSystemRepresentation], O_RDWR | O_CREAT, 0666);
    if (_lock_fd < 0) {
      NSLog(@"[CacheWriter] Failed to open file for locking %@", lockPath);
      [self release];
      return nil;
    }
    while (flock(_lock_fd, LOCK_EX)) {
      if (errno == EINTR)
        continue;
      NSLog(@"[CacheWriter] Failed to lock DB: %s", strerror(errno));
      [self release];
      return nil;
    }

    if (sqlite3_open_v2(
            [dbPath fileSystemRepresentation], &_db, //
            SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOMUTEX, NULL
        ) != SQLITE_OK) {
      NSLog(@"[CacheWriter] Failed to open DB: %s", sqlite3_errmsg(_db));
      [self release];
      return nil;
    }

    sqlite3_busy_timeout(_db, kBusyTimeoutMs);
    sqlite3_stmt *mode = NULL;
    int rc = sqlite3_prepare_v2(_db, "PRAGMA journal_mode=WAL;", -1, &mode, NULL);
    if (rc == SQLITE_OK)
      rc = sqlite3_step(mode);
    const char *journal = rc == SQLITE_ROW ? (const char *)sqlite3_column_text(mode, 0) : NULL;
    bool wal = journal && sqlite3_stricmp(journal, "wal") == 0;
    if (!wal)
      NSLog(@"[CacheWriter] Failed to enable WAL: %s", journal ? journal : sqlite3_errmsg(_db));
    sqlite3_finalize(mode);
    if (!wal) {
      [self release];
      return nil;
    }
    if (sqlite3_exec(_db, "PRAGMA synchronous=NORMAL;", NULL, NULL, NULL) != SQLITE_OK) {
      NSLog(@"[CacheWriter] Failed to set synchronous=NORMAL: %s", sqlite3_errmsg(_db));
      [self release];
      return nil;
    }

    NSString *tableName = [NSString stringWithFormat:@"cache_%llu", version];
    NSString *sqlCreate = [NSString stringWithFormat:@"CREATE TABLE IF NOT EXISTS %@ ("
                                                      "key BLOB PRIMARY KEY, "
                                                      "value BLOB NOT NULL);",
                                                     tableName];

    char *errMsg = NULL;
    if (sqlite3_exec(_db, sqlCreate.UTF8String, NULL, NULL, &errMsg) != SQLITE_OK) {
      NSLog(@"[CacheWriter] Failed to create table: %s", errMsg);
      sqlite3_free(errMsg);
    }

    flock(_lock_fd, LOCK_UN);

    NSString *sqlSet = [NSString stringWithFormat:@"INSERT OR REPLACE INTO %@ (key, value) VALUES (?, ?);", tableName];
    NSString *sqlDelete = [NSString stringWithFormat:@"DELETE FROM %@ WHERE key = ?;", tableName];
    if (sqlite3_prepare_v2(_db, sqlSet.UTF8String, -1, &_stmt, NULL) != SQLITE_OK ||
        sqlite3_prepare_v2(_db, sqlDelete.UTF8String, -1, &_delete_stmt, NULL) != SQLITE_OK) {
      NSLog(@"[CacheWriter] Failed to prepare write: %s", sqlite3_errmsg(_db));
      [self release];
      return nil;
    }
  }
  return self;
}

- (void)set:(NSData *)key value:(dispatch_data_t)value {
  // holds the key and the value until the block has run
  NSArray *write = [[NSArray alloc] initWithObjects:key, value ? (id)value : [NSNull null], nil];
  [_queued add:write];
  // the queue can outlive its caller: keep the writer until the block has run
  CacheWriter *writer = [self retain];
  dispatch_async(writes(), ^{
    [writer write:key value:value];
    // from here on a lookup finds it in the store
    [writer->_queued remove:write];
    [write release];
    [writer release];
  });
}

- (BOOL)lockStore {
  while (flock(_lock_fd, LOCK_EX)) {
    if (errno == EINTR)
      continue;
    NSLog(@"[CacheWriter] Failed to lock DB: %s", strerror(errno));
    return NO;
  }
  return YES;
}

- (void)write:(NSData *)key value:(dispatch_data_t)value {
  if (![self lockStore])
    return;
  sqlite3_stmt *stmt = value ? _stmt : _delete_stmt;
  sqlite3_reset(stmt);
  sqlite3_clear_bindings(stmt);
  sqlite3_bind_blob64(stmt, 1, key.bytes, key.length, SQLITE_STATIC);

  const void *bytes = NULL;
  size_t length = 0;
  dispatch_data_t flat = value ? dispatch_data_create_map(value, &bytes, &length) : NULL;
  if (value)
    sqlite3_bind_blob64(stmt, 2, bytes, length, SQLITE_STATIC);

  if (sqlite3_step(stmt) != SQLITE_DONE)
    NSLog(@"[CacheWriter] Failed to write: %s", sqlite3_errmsg(_db));

  // SQLITE_STATIC borrows both blobs: reset finishes the statement before either is released
  sqlite3_reset(stmt);
  if (flat)
    dispatch_release(flat);
  flock(_lock_fd, LOCK_UN);
}

// two processes can have read the same old list. append to the row as it stands at write time
- (void)indexArchive:(uint64_t)file keys:(NSData *)keys stride:(uint64_t)stride {
  if (!_archive_stmt) {
    NSString *sql = [NSString stringWithFormat:
        @"INSERT INTO cache_%llu (key, value) VALUES (?, ?) ON CONFLICT(key) DO UPDATE SET value = "
         "CASE WHEN length(value) %% %zu THEN excluded.value ELSE "
         "CAST(substr(value, -%zu) || excluded.value AS BLOB) END",
        _version, sizeof(file), (WMTArchiveFileLimit - 1) * sizeof(file)];
    if (sqlite3_prepare_v2(_db, sql.UTF8String, -1, &_archive_stmt, NULL) != SQLITE_OK) {
      NSLog(@"[CacheWriter] Failed to prepare archive index: %s", sqlite3_errmsg(_db));
      return;
    }
  }
  NSMutableData *key = [NSMutableData dataWithBytes:&stride length:sizeof(stride)];
  [key increaseLengthBy:stride];
  const char *skip = (getenv("MULLION_AIRCONV_SKIP") ?: getenv("DXMT_AIRCONV_SKIP"));
  if (skip)
    [key appendBytes:skip length:strlen(skip)];
  if (![self lockStore])
    return;
  int rc = sqlite3_exec(_db, "BEGIN IMMEDIATE", NULL, NULL, NULL);
  if (rc == SQLITE_OK)
    rc = sqlite3_bind_blob(_archive_stmt, 2, &file, sizeof(file), SQLITE_STATIC);
  for (size_t offset = 0; rc == SQLITE_OK && offset < keys.length; offset += stride) {
    memcpy((uint8_t *)key.mutableBytes + sizeof(stride), (const uint8_t *)keys.bytes + offset, stride);
    rc = sqlite3_bind_blob64(_archive_stmt, 1, key.bytes, key.length, SQLITE_TRANSIENT);
    if (rc == SQLITE_OK) {
      rc = sqlite3_step(_archive_stmt);
      int reset = sqlite3_reset(_archive_stmt);
      if (rc == SQLITE_DONE)
        rc = reset;
    }
  }
  sqlite3_clear_bindings(_archive_stmt);
  if (rc == SQLITE_OK)
    rc = sqlite3_exec(_db, "COMMIT", NULL, NULL, NULL);
  if (rc != SQLITE_OK) {
    NSLog(@"[CacheWriter] Failed to index archive: %s", sqlite3_errmsg(_db));
    if (!sqlite3_get_autocommit(_db))
      sqlite3_exec(_db, "ROLLBACK", NULL, NULL, NULL);
  }
  flock(_lock_fd, LOCK_UN);
}

- (void)dealloc {
  if (_stmt)
    sqlite3_finalize(_stmt);
  sqlite3_finalize(_archive_stmt);
  if (_delete_stmt)
    sqlite3_finalize(_delete_stmt);
  if (_db)
    sqlite3_close(_db);
  if (_lock_fd >= 0)
    close(_lock_fd);
  [_queued release];
  [super dealloc];
}

@end

int
_CacheReader_alloc_init(void *obj) {
  struct unixcall_cache_alloc_init *params = obj;
  NSString *path = [[NSString alloc] initWithCString:params->path.ptr encoding:NSUTF8StringEncoding];
  params->ret_cache = (obj_handle_t)[[CacheReader alloc] initWithPath:path version:params->version];
  [path release];
  return 0;
}

int
_CacheReader_get(void *obj) {
  struct unixcall_cache_get *params = obj;
  NSMutableData *key = [[NSMutableData alloc] initWithBytes:&params->key_length length:sizeof(params->key_length)];
  [key appendBytes:params->key.ptr length:params->key_length];
  const char *skip = (getenv("MULLION_AIRCONV_SKIP") ?: getenv("DXMT_AIRCONV_SKIP"));
  if (skip)
    [key appendBytes:skip length:strlen(skip)];
  CacheReader *reader = (CacheReader *)params->cache;
  params->ret_data = (obj_handle_t)[reader get:key];
  [key release];
  return 0;
}

int
_CacheWriter_alloc_init(void *obj) {
  struct unixcall_cache_alloc_init *params = obj;
  NSString *path = [[NSString alloc] initWithCString:params->path.ptr encoding:NSUTF8StringEncoding];
  params->ret_cache = (obj_handle_t)[[CacheWriter alloc] initWithPath:path version:params->version];
  [path release];
  return 0;
}

int
_CacheWriter_set(void *obj) {
  struct unixcall_cache_set *params = obj;
  // airconv reads the Unix environment, which Windows environment changes do not update
  NSMutableData *key = [[NSMutableData alloc] initWithBytes:&params->key_length length:sizeof(params->key_length)];
  [key appendBytes:params->key.ptr length:params->key_length];
  const char *skip = (getenv("MULLION_AIRCONV_SKIP") ?: getenv("DXMT_AIRCONV_SKIP"));
  if (skip)
    [key appendBytes:skip length:strlen(skip)];
  CacheWriter *writer = (CacheWriter *)params->cache;
  [writer set:key value:(dispatch_data_t)params->value_data];
  [key release];
  return 0;
}

void
cache_index_archive(const struct unixcall_generic_index_archive *params) {
  uint64_t stride = params->stride, file = params->file;
  if (!stride || !params->count || params->count > SIZE_MAX / stride)
    return;
  CacheWriter *writer = (CacheWriter *)params->writer;
  NSData *keys = [[NSData alloc] initWithBytes:params->keys.ptr length:params->count * stride];
  dispatch_async(writes(), ^{
    @autoreleasepool {
      [writer indexArchive:file keys:keys stride:stride];
    }
  });
  [keys release];
}

int
_WMTRemoveOtherVersions(void *obj) {
  struct unixcall_remove_other_versions *params = obj;
  // the calling thread may have no pool of its own
  @autoreleasepool {
    NSString *stem = resolve_cache_dir([NSString stringWithUTF8String:params->stem.ptr], true);
    NSMutableData *archives = [NSMutableData data];
    if (stem)
      remove_other_versions(stem, [NSString stringWithUTF8String:params->kept.ptr], archives);
    params->ret_archives =
        (obj_handle_t)dispatch_data_create(archives.bytes, archives.length, nil, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
  }
  return 0;
}

#ifndef MULLION_NO_PRIVATE_API

extern void MTLSetShaderCachePath(NSString* path);
extern NSString* MTLGetShaderCachePath();

// Metal keeps a working folder ("gpuarchiver-" and six digits) in its cache folder for every binary archive that is
// added to, and leaves it there when the archive and its process are gone (macOS 27.3, 1.6 MB each). every process
// holds the cache folder's lock shared for as long as it lives, so one that takes it alone finds only folders of
// processes that ended: those are removed, off this thread. the lock is this process's alone: one it starts (Wine's
// explorer) does not keep it
static void
remove_archive_folders(NSString *cache) {
  int lock = open([cache stringByAppendingPathComponent:@"mullion.lock"].fileSystemRepresentation,
                  O_RDWR | O_CREAT | O_CLOEXEC, 0666);
  if (lock < 0)
    return;
  NSMutableArray<NSString *> *ended = [NSMutableArray array];
  if (!flock(lock, LOCK_EX | LOCK_NB)) {
    for (NSString *name in [[NSFileManager defaultManager] contentsOfDirectoryAtPath:cache error:nil])
      if ([name hasPrefix:@"gpuarchiver-"])
        [ended addObject:[cache stringByAppendingPathComponent:name]];
    // Metal's archiveUsage.db has a 1 MB LMDB map and is never trimmed; once full, every write fails with MDB_MAP_FULL.
    // Remove it synchronously while we hold LOCK_EX before Metal opens it, once past 768 KB.
    NSString *usage = [cache stringByAppendingPathComponent:@"archiveUsage.db"];
    struct stat st;
    if (!stat([usage stringByAppendingPathComponent:@"data.mdb"].fileSystemRepresentation, &st) &&
        st.st_size >= (768 << 10))
      [[NSFileManager defaultManager] removeItemAtPath:usage error:nil];
  }
  // another process has it alone for moments only. one that is stuck with it does not keep this one from starting
  for (int tries = 0; tries < 100 && flock(lock, LOCK_SH | LOCK_NB) && (errno == EWOULDBLOCK || errno == EINTR); tries++)
    usleep(10000);
  if (ended.count)
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
      for (NSString *folder in ended)
        [[NSFileManager defaultManager] removeItemAtPath:folder error:nil];
    });
}

// the bytes a folder takes on disk
static uint64_t
folder_bytes(NSString *folder) {
  uint64_t total = 0;
  NSDirectoryEnumerator *walk = [[NSFileManager defaultManager]
                 enumeratorAtURL:[NSURL fileURLWithPath:folder]
      includingPropertiesForKeys:@[ NSURLTotalFileAllocatedSizeKey ]
                         options:0
                    errorHandler:nil];
  for (NSURL *file in walk) {
    NSNumber *size = nil;
    [file getResourceValue:&size forKey:NSURLTotalFileAllocatedSizeKey error:nil];
    total += size.unsignedLongLongValue;
  }
  return total;
}

// each program keeps its Metal cache in a folder of its own ("app.mach9/<tree>/<exe>/com.apple.metal"), which grows by
// every pipeline it compiles, and nothing removed a program's once it was no longer played (2.9 GB for one game here).
// the folders of all programs that ran Mullion are held to MULLION_METAL_CACHE_LIMIT MB (default 8192; 0: no limit),
// checked at most once a day: past it, the folders of the programs launched longest ago are emptied, off this thread,
// but never one a running process holds (its lock), nor this process's own. a launch is recorded as its lock's time.
//
// the tree is that of the DXGI that names the folder. with DXMT's it is "dxmt", and "mullion" has what older builds
// left. a program can also run Direct3D 11 alone, which loads none of Mullion: every process of DXMT's DXGI holds
// "dxmt.lock", so that one, not Mullion's, tells there whether a folder is in use. a folder without it is left alone
//
// a program that starts tries for the lock for a second, so what goes is only moved aside under it, and deleted after
static NSArray<NSString *> *
cache_trees(NSString *tree) {
  if ([tree.lastPathComponent isEqualToString:@"mullion"])
    return @[ tree ];
  if ([tree.lastPathComponent isEqualToString:@"dxmt"])
    return @[ tree, [[tree stringByDeletingLastPathComponent] stringByAppendingPathComponent:@"mullion"] ];
  return @[]; // not the folders a DXGI names
}

static NSString *
folder_lock(NSString *folder, NSString *tree) {
  bool dxmt = [tree.lastPathComponent isEqualToString:@"dxmt"];
  return [folder stringByAppendingPathComponent:dxmt ? @"dxmt.lock" : @"mullion.lock"];
}

static NSString *
moved_aside(NSString *folder) {
  return [[folder stringByDeletingLastPathComponent] stringByAppendingPathComponent:@"removed"];
}

static void
limit_cache_folders(NSString *cache) {
  const char *given = getenv("MULLION_METAL_CACHE_LIMIT");
  uint64_t limit = (given && *given ? strtoull(given, NULL, 10) : 8192) << 20;
  utimes([cache stringByAppendingPathComponent:@"mullion.lock"].fileSystemRepresentation, NULL);
  if (!limit)
    return;
  NSString *programs = [[cache stringByDeletingLastPathComponent] stringByDeletingLastPathComponent];
  NSString *metal = cache.lastPathComponent;
  NSArray<NSString *> *trees = cache_trees(programs);
  if (!trees.count)
    return;
  // sizing every program's folder walks thousands of files, CPU time a game or a test pays at its start: once a day
  NSString *stamp = [programs stringByAppendingPathComponent:@".limited"];
  struct stat st;
  if (!stat(stamp.fileSystemRepresentation, &st) && time(NULL) - st.st_mtimespec.tv_sec < 24 * 3600)
    return;
  close(open(stamp.fileSystemRepresentation, O_WRONLY | O_CREAT | O_CLOEXEC, 0666));
  utimes(stamp.fileSystemRepresentation, NULL);
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_BACKGROUND, 0), ^{
    @autoreleasepool {
      NSMutableArray<NSArray *> *folders = [NSMutableArray array]; // [path, last launch, bytes, lock]
      uint64_t total = 0;
      for (NSString *tree in trees)
        for (NSString *name in [[NSFileManager defaultManager] contentsOfDirectoryAtPath:tree error:nil]) {
          NSString *folder = [[tree stringByAppendingPathComponent:name] stringByAppendingPathComponent:metal];
          NSString *ran = [folder stringByAppendingPathComponent:@"mullion.lock"], *lock = folder_lock(folder, tree);
          BOOL directory = NO;
          if (![[NSFileManager defaultManager] fileExistsAtPath:folder isDirectory:&directory] || !directory ||
              (![ran isEqualToString:lock] && ![[NSFileManager defaultManager] fileExistsAtPath:ran]))
            continue;
          // of a process that ended before it had deleted them
          [[NSFileManager defaultManager] removeItemAtPath:moved_aside(folder) error:nil];
          uint64_t bytes = folder_bytes(folder);
          total += bytes;
          if ([folder isEqualToString:cache])
            continue;
          struct stat st;
          double launched = !stat(lock.fileSystemRepresentation, &st) ? st.st_mtimespec.tv_sec
                            : !stat(folder.fileSystemRepresentation, &st) ? st.st_mtimespec.tv_sec : 0;
          [folders addObject:@[ folder, @(launched), @(bytes), lock ]];
        }
      [folders sortUsingComparator:^NSComparisonResult(NSArray *a, NSArray *b) {
        return [a[1] compare:b[1]];
      }];
      for (NSArray *entry in folders) {
        if (total <= limit)
          break;
        NSString *folder = entry[0], *path = entry[3];
        // only an old Mullion's folder can be without its own lock; one without DXMT's may be in use by a DXMT without it
        int create = [path.lastPathComponent isEqualToString:@"mullion.lock"] ? O_CREAT : 0;
        int lock = open(path.fileSystemRepresentation, O_RDWR | create | O_CLOEXEC, 0666);
        if (lock < 0)
          continue;
        if (!flock(lock, LOCK_EX | LOCK_NB)) {
          NSString *removed = moved_aside(folder);
          mkdir(removed.fileSystemRepresentation, 0777);
          for (NSString *name in [[NSFileManager defaultManager] contentsOfDirectoryAtPath:folder error:nil])
            if (![@[ @"mullion.lock", @"dxmt.lock" ] containsObject:name])
              rename([folder stringByAppendingPathComponent:name].fileSystemRepresentation,
                     [removed stringByAppendingPathComponent:name].fileSystemRepresentation);
          flock(lock, LOCK_UN);
          [[NSFileManager defaultManager] removeItemAtPath:removed error:nil];
          NSLog(@"[mullion] the Metal caches past %llu MB: emptied %@ (%llu MB)", limit >> 20, folder,
                [entry[2] unsignedLongLongValue] >> 20);
          total -= [entry[2] unsignedLongLongValue];
        }
        close(lock);
      }
    }
  });
}

// once a process: it keeps the lock for as long as it lives, so a second time would find its own folder in use
static void
clean_cache_folder(NSString *cache) {
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    remove_archive_folders(cache);
    limit_cache_folders(cache);
  });
}

void
clean_metal_shader_cache(void) {
  @autoreleasepool {
    NSString *cache = MTLGetShaderCachePath();
    NSString *tree = [[cache stringByDeletingLastPathComponent] stringByDeletingLastPathComponent];
    if ([[tree stringByDeletingLastPathComponent].lastPathComponent isEqualToString:@"app.mach9"])
      clean_cache_folder(cache);
  }
}

int
_WMTSetMetalShaderCachePath(void *obj) {
  struct unixcall_setmetalcachepath *params = obj;
  NSString *path = [[NSString alloc] initWithCString:params->path.ptr encoding:NSUTF8StringEncoding];
  NSString *resolved_path = resolve_cache_dir(path, false);
  MTLSetShaderCachePath(resolved_path);
  params->ret_success = [MTLGetShaderCachePath() isEqualToString:resolved_path];
  if (params->ret_success)
    clean_cache_folder(resolved_path);
  [path release];
  return 0;
};

#else

int
WMTSetMetalShaderCachePath(void *obj) {
  struct unixcall_setmetalcachepath *params = obj;
  params->ret_success = 0;
  return 0;
}

void
clean_metal_shader_cache(void) {}

#endif
