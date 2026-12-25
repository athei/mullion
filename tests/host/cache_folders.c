// contract: what a program that starts removes from Metal's cache folders (src/winemetal/unix/cache.c). with DXMT's DXGI
// they are below "app.mach9/dxmt", and "app.mach9/mullion" has those of older builds.
// - in its own folder: the working folders and the nearly full archiveUsage.db of processes that ended, but nothing
//   while another process holds the folder's "mullion.lock". a process that never gives it up does not stop the start;
// - past MULLION_METAL_CACHE_LIMIT, the contents of other programs' folders, the one launched longest ago first and no
//   more than it takes, checked once a day. a folder stays while a process holds its "dxmt.lock", which can run
//   Direct3D 11 alone, and goes after it. one that has no such lock to ask stays, and so does one of a program that
//   never ran Mullion, which does not count either. the locks themselves stay, since a process that starts holds them
//   by their files.
// every folder is below a temporary one: the caches of real programs are never in reach.
#import <Foundation/Foundation.h>
#include <spawn.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>

extern void MTLSetShaderCachePath(NSString *path);
extern char **environ;
void clean_metal_shader_cache(void);

enum { kMegabytes = 4 };
static char root[PATH_MAX];
static int wrong;

static const char *
at(const char *folder, const char *name) {
  static char paths[4][PATH_MAX];
  static unsigned next;
  char *path = paths[next++ % 4];
  snprintf(path, PATH_MAX, "%s/app.mach9/%s/com.apple.metal/%s", root, folder, name);
  return path;
}

static bool
there(const char *folder, const char *name) {
  struct stat st;
  return !lstat(at(folder, name), &st);
}

static void
expect(bool ok, const char *what) {
  if (ok)
    return;
  printf("wrong: %s\n", what);
  wrong++;
}

static void
make(const char *folder, const char *name, size_t bytes, time_t launched) {
  NSString *path = [NSString stringWithUTF8String:at(folder, name)];
  [[NSFileManager defaultManager] createDirectoryAtPath:[path stringByDeletingLastPathComponent]
                            withIntermediateDirectories:YES
                                             attributes:nil
                                                  error:nil];
  NSMutableData *data = [NSMutableData dataWithLength:bytes];
  memset(data.mutableBytes, 0x5a, bytes); // zeros might take no space on disk
  expect([data writeToFile:path atomically:NO], "a file of the test was written");
  struct timeval times[2] = {{launched, 0}, {launched, 0}};
  if (launched)
    utimes(path.fileSystemRepresentation, times);
}

// a program's folder with `kMegabytes` of cache, last launched at `launched`, and the locks its processes left
static void
program(const char *folder, time_t launched, bool mullion, bool dxmt) {
  make(folder, "cache", kMegabytes << 20, 0);
  if (mullion)
    make(folder, "mullion.lock", 0, launched);
  if (dxmt)
    make(folder, "dxmt.lock", 0, launched);
  struct timeval times[2] = {{launched, 0}, {launched, 0}};
  utimes(at(folder, "."), times);
}

static int
hold(const char *folder, const char *name) {
  int lock = open(at(folder, name), O_RDWR | O_CREAT | O_CLOEXEC, 0666);
  expect(lock >= 0 && !flock(lock, LOCK_SH | LOCK_NB), "the test holds a lock");
  return lock;
}

// a process of the program "own" starts: it cleans up, and lives until `gone` and then `after` are gone
static void
start(const char *self, const char *gone, const char *after) {
  char *const argv[] = {(char *)self, "start", root, (char *)gone, (char *)after, NULL};
  pid_t pid;
  int status = -1;
  if (posix_spawn(&pid, self, NULL, NULL, argv, environ) || waitpid(pid, &status, 0) != pid)
    status = -1;
  expect(!status, "the program that starts ended in order");
}

int
main(int argc, char **argv) {
  @autoreleasepool {
    if (argc > 4 && !strcmp(argv[1], "start")) {
      struct stat st;
      alarm(30); // ends one that waits for a lock
      strlcpy(root, argv[2], sizeof(root));
      MTLSetShaderCachePath([[NSString stringWithUTF8String:at("dxmt/own", ".")] stringByStandardizingPath]);
      clean_metal_shader_cache();
      for (unsigned path = 3, waited = 0; path < 5; path++)
        for (; !lstat(argv[path], &st) && waited < 10000; waited += 20)
          usleep(20000);
      return 0;
    }
    snprintf(root, sizeof(root), "%s/mullion_cache_folders.XXXXXX", NSTemporaryDirectory().fileSystemRepresentation);
    if (!mkdtemp(root))
      return printf("failed: no temporary directory\n"), 1;

    make("dxmt/own", "gpuarchiver-0000aa/file", 1000, 0);
    make("dxmt/own", "archiveUsage.db/data.mdb", 900 << 10, 0);
    program("dxmt/running", 1000, true, true);
    program("dxmt/played", 2000, true, true);
    program("mullion/older", 3000, false, false);
    program("dxmt/recent", 4000, true, true);
    program("dxmt/unknown", 500, true, false);
    program("dxmt/d3d11", 400, false, true);

    // 21 MB in the folders that count, of 4 MB each and the program's own: two have to go
    setenv("MULLION_METAL_CACHE_LIMIT", "14", 1);
    int beside = hold("dxmt/own", "mullion.lock"), running = hold("dxmt/running", "dxmt.lock");
    start(argv[0], at("mullion/older", "cache"), at("mullion/older", "../removed"));
    expect(there("dxmt/own", "gpuarchiver-0000aa"), "a working folder stays while another process of the program lives");
    expect(there("dxmt/own", "archiveUsage.db/data.mdb"), "so does the record of the archives");
    expect(there("dxmt/running", "cache"), "the folder of a running program stays");
    expect(!there("dxmt/played", "cache"), "the folder launched longest ago is emptied");
    expect(there("dxmt/played", "mullion.lock") && there("dxmt/played", "dxmt.lock"), "its locks stay");
    expect(!there("mullion/older", "cache"), "an older build's folder is emptied");
    expect(!there("mullion/older", "../removed"), "what was moved aside is deleted");
    expect(there("dxmt/recent", "cache"), "no folder is emptied once the limit is met");
    expect(there("dxmt/unknown", "cache"), "a folder without DXMT's lock stays");
    expect(there("dxmt/d3d11", "cache"), "the folder of a program that never ran Mullion stays");

    // the limit was checked today: nothing goes but from the program's own folder
    close(running);
    close(beside);
    start(argv[0], at("dxmt/own", "gpuarchiver-0000aa"), "");
    expect(!there("dxmt/own", "gpuarchiver-0000aa"), "a working folder of a process that ended goes");
    expect(!there("dxmt/own", "archiveUsage.db"), "the nearly full record of the archives goes");
    expect(there("dxmt/running", "cache"), "the limit is checked once a day");

    // a process that is stuck while it has the program's folder alone
    int stuck = open(at("dxmt/own", "mullion.lock"), O_RDWR | O_CLOEXEC);
    expect(stuck >= 0 && !flock(stuck, LOCK_EX | LOCK_NB), "the test holds the lock alone");
    start(argv[0], "", "");
    close(stuck);

    // the next day, with a record that has room, and what a process left that ended before it had deleted it
    make("dxmt/own", "archiveUsage.db/data.mdb", 200 << 10, 0);
    make("dxmt/unknown", "../removed/cache", 1000, 0);
    unlink([NSString stringWithFormat:@"%s/app.mach9/dxmt/.limited", root].fileSystemRepresentation);
    setenv("MULLION_METAL_CACHE_LIMIT", "1", 1);
    start(argv[0], at("dxmt/recent", "cache"), at("dxmt/recent", "../removed"));
    expect(there("dxmt/own", "archiveUsage.db/data.mdb"), "a record of the archives with room stays");
    expect(!there("dxmt/running", "cache"), "the folder of a program that has ended goes");
    expect(!there("dxmt/recent", "cache"), "every folder that may go does, if it takes that");
    expect(there("dxmt/unknown", "cache"), "a folder without DXMT's lock stays past any limit");
    expect(there("dxmt/d3d11", "cache"), "and so does one of a program that never ran Mullion");
    expect(!there("dxmt/unknown", "../removed"), "what an ended process had moved aside is deleted");

    [[NSFileManager defaultManager] removeItemAtPath:[NSString stringWithUTF8String:root] error:nil];
    if (wrong)
      return printf("failed: %d wrong results\n", wrong), 1;
    return printf("passed\n"), 0;
  }
}
