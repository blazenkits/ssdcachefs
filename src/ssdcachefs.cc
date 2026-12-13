// ssdcachefs: a FUSE filesystem that mirrors a source directory (on a slow
// HDD) and keeps whole-file copies of recently read files in an SSD cache
// directory, evicting least-recently-used files past a size limit.
//
// Reads of cached files are served with FUSE passthrough (Linux >= 6.9):
// the kernel reads the SSD copy directly, so the daemon is not involved in
// read()/mmap() at all and throughput matches the SSD.

#define FUSE_USE_VERSION 318
#include <fuse_lowlevel.h>

#include <dirent.h>
#include <fcntl.h>
#include <getopt.h>
#include <linux/fuse.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/sendfile.h>
#include <sys/un.h>
#include <sys/xattr.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cinttypes>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

// ---------------------------------------------------------------------------
// Options and logging

struct Options {
    std::string source;
    std::string mountpoint;
    std::string cache_dir;
    uint64_t cache_max = 0;
    uint64_t min_free = 1ull << 30;   // keep this much free on the cache fs
    double timeout = 10.0;            // kernel entry/attr cache timeout (s)
    unsigned max_threads = 64;
    bool no_passthrough = false;
    bool debug = false;
    int verbose = 0;                  // 1: misses/evictions, 2: also hits
    std::string fuse_opts;
    unsigned test_copy_delay_ms = 0;  // testing only: slow the copy down
};

Options g_opt;
std::atomic<bool> g_pt{false};       // passthrough active for this session
fuse_session* g_se = nullptr;

void logmsg(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void logmsg(const char* fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    fprintf(stderr, "%s\n", buf);
}

// Log only at verbosity `level` or above (see --verbose).
#define logv(level, ...) \
    do { if (g_opt.verbose >= (level)) logmsg(__VA_ARGS__); } while (0)

std::string human(uint64_t b) {
    char s[32];
    const char* u[] = {"B", "KiB", "MiB", "GiB", "TiB"};
    double v = double(b);
    int i = 0;
    while (v >= 1024 && i < 4) { v /= 1024; ++i; }
    snprintf(s, sizeof s, i ? "%.1f %s" : "%.0f %s", v, u[i]);
    return s;
}

std::string proc_path(int fd) { return "/proc/self/fd/" + std::to_string(fd); }

int64_t mtime_ns(const struct stat& st) {
    return int64_t(st.st_mtim.tv_sec) * 1000000000 + st.st_mtim.tv_nsec;
}

double now_s() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

// ---------------------------------------------------------------------------
// Inodes. Each FUSE inode holds an O_PATH fd to the source file, so renames
// on the source never confuse us. The FUSE node id is the Inode pointer.

struct Inode {
    int fd = -1;
    dev_t dev = 0;
    ino_t ino = 0;
    uint64_t nlookup = 0;   // guarded by g_inodes_mtx

    // Passthrough backing state. The kernel allows one backing file per
    // inode at a time, so all passthrough opens of an inode share it.
    std::mutex m;
    int backing_id = 0;
    int backing_fd = -1;
    int backing_refs = 0;
    bool backing_cache = false;     // backing file is the SSD copy
    int backing_acc = O_RDONLY;     // access mode of backing_fd
    // Source size/mtime the SSD backing copy was made from. A later open
    // must not share the backing if the source has changed since.
    uint64_t backing_src_size = 0;
    int64_t backing_src_mtime = 0;
};

Inode g_root;
std::mutex g_inodes_mtx;
std::map<std::pair<dev_t, ino_t>, Inode*> g_inodes;

Inode& get_inode(fuse_ino_t ino) {
    return ino == FUSE_ROOT_ID ? g_root : *reinterpret_cast<Inode*>(ino);
}

struct FileHandle {
    Inode* in = nullptr;
    int fd = -1;          // own fd when not passthrough
    bool pt = false;      // uses the inode's shared passthrough backing
    bool writable = false;
    bool from_cache = false;
};

FileHandle* get_fh(fuse_file_info* fi) { return reinterpret_cast<FileHandle*>(fi->fh); }

int fh_fd(FileHandle* fh) { return fh->pt ? fh->in->backing_fd : fh->fd; }

// ---------------------------------------------------------------------------
// The SSD cache. Files live in <cache>/data/<hex source inode>, carrying the
// source size and mtime as xattrs. Everything else is rebuilt at startup.

const char* XA_SIZE = "user.ssdcachefs.src_size";
const char* XA_MTIME = "user.ssdcachefs.src_mtime_ns";
const char* XA_INO = "user.ssdcachefs.src_ino";
const char* MARKER = ".ssdcachefs";  // in --cache-dir; marks it as ours

class Cache {
public:
    bool init(const std::string& dir, uint64_t limit);
    // Returns a read-only fd of a valid SSD copy of the source file `in`,
    // copying it from the source first if needed, or -1 to use the source.
    // On success *src_st (if given) is the source stat the copy matches.
    int open(Inode& in, struct stat* src_st = nullptr);
    void invalidate(const Inode& in, const char* why);

private:
    struct Entry {
        uint64_t size;
        int64_t mtime;
        std::list<ino_t>::iterator it;
    };
    static std::string name(ino_t ino) {
        char s[32];
        snprintf(s, sizeof s, "%" PRIx64, uint64_t(ino));
        return s;
    }
    void evict_locked(ino_t ino, const char* why);
    bool make_room_locked(uint64_t size);
    int fill(Inode& in, const struct stat& st);
    int copy_data(int src, int dst, uint64_t size);

    std::mutex m_;
    std::unordered_map<ino_t, Entry> map_;
    std::list<ino_t> lru_;     // front = most recently used
    uint64_t total_ = 0, reserved_ = 0, limit_ = 0;
    int data_fd_ = -1;
    std::string data_dir_;
};

Cache g_cache;

bool read_xattr_num(int fd, const char* name, int64_t* out) {
    char buf[32];
    ssize_t n = fgetxattr(fd, name, buf, sizeof buf - 1);
    if (n <= 0) return false;
    buf[n] = 0;
    char* end;
    errno = 0;
    long long v = strtoll(buf, &end, 10);
    if (errno || *end) return false;
    *out = v;
    return true;
}

bool write_xattr_num(int fd, const char* name, int64_t v) {
    std::string s = std::to_string(v);
    return fsetxattr(fd, name, s.data(), s.size(), 0) == 0;
}

// True if `dir` has entries other than "." and "..".
bool dir_has_entries(int dirfd_) {
    int fd = dup(dirfd_);
    DIR* d = fdopendir(fd);
    if (!d) { close(fd); return true; }
    bool any = false;
    while (dirent* de = readdir(d))
        if (strcmp(de->d_name, ".") && strcmp(de->d_name, "..")) { any = true; break; }
    closedir(d);
    return any;
}

bool Cache::init(const std::string& dir, uint64_t limit) {
    limit_ = limit;
    data_dir_ = dir + "/data";
    std::string marker = dir + "/" + MARKER;
    if (mkdir(dir.c_str(), 0700) < 0 && errno != EEXIST) {
        logmsg("error: cannot create %s: %s", dir.c_str(), strerror(errno));
        return false;
    }
    if (mkdir(data_dir_.c_str(), 0700) < 0 && errno != EEXIST) {
        logmsg("error: cannot create %s: %s", data_dir_.c_str(), strerror(errno));
        return false;
    }
    data_fd_ = ::open(data_dir_.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (data_fd_ < 0) {
        logmsg("error: cannot open %s: %s", data_dir_.c_str(), strerror(errno));
        return false;
    }
    // Make sure this instance is the only one using the cache directory.
    if (flock(data_fd_, LOCK_EX | LOCK_NB) < 0) {
        logmsg("error: cache dir %s is in use by another process", data_dir_.c_str());
        return false;
    }
    // The startup scan deletes invalid entries, so only ever scan a folder
    // this program created: one that has our marker file, or is empty.
    if (access(marker.c_str(), F_OK) < 0) {
        if (dir_has_entries(data_fd_)) {
            logmsg("error: %s has files but no %s marker, so it was not created by "
                   "ssdcachefs; refusing to use it. Point --cache-dir at a new or "
                   "empty directory.", data_dir_.c_str(), marker.c_str());
            return false;
        }
        int mfd = ::open(marker.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        const char text[] = "ssdcachefs cache directory. Files in data/ are copies and "
                            "may be deleted at any time.\n";
        if (mfd < 0 || write(mfd, text, sizeof text - 1) < 0 || fsync(mfd) < 0) {
            logmsg("error: cannot create %s: %s", marker.c_str(), strerror(errno));
            if (mfd >= 0) close(mfd);
            return false;
        }
        close(mfd);
    }

    // Scan existing entries; order them by atime (last use).
    struct Found { ino_t ino; uint64_t size; int64_t mtime; int64_t atime; };
    std::vector<Found> found;
    int dfd = dup(data_fd_);
    DIR* d = fdopendir(dfd);
    if (!d) { close(dfd); return false; }
    unsigned dropped = 0, ignored = 0;
    while (dirent* de = readdir(d)) {
        if (de->d_name[0] == '.') continue;
        auto drop = [&] { unlinkat(data_fd_, de->d_name, 0); ++dropped; };
        char* end;
        errno = 0;
        unsigned long long ino = strtoull(de->d_name, &end, 16);
        // Never delete anything that cannot be one of our entries.
        struct stat lst;
        if (errno || *end || name(ino) != de->d_name ||
            fstatat(data_fd_, de->d_name, &lst, AT_SYMLINK_NOFOLLOW) < 0 ||
            !S_ISREG(lst.st_mode)) {
            logmsg("warning: ignoring unexpected entry %s/%s", data_dir_.c_str(), de->d_name);
            ++ignored;
            continue;
        }
        int fd = openat(data_fd_, de->d_name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) { drop(); continue; }
        struct stat st;
        int64_t size, mtime, xino;
        bool ok = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
                  read_xattr_num(fd, XA_SIZE, &size) &&
                  read_xattr_num(fd, XA_MTIME, &mtime) &&
                  read_xattr_num(fd, XA_INO, &xino) &&
                  uint64_t(xino) == ino && st.st_size == size;
        close(fd);
        if (!ok) { drop(); continue; }
        int64_t atime = int64_t(st.st_atim.tv_sec) * 1000000000 + st.st_atim.tv_nsec;
        found.push_back({ino_t(ino), uint64_t(size), mtime, atime});
    }
    closedir(d);
    std::sort(found.begin(), found.end(),
              [](const Found& a, const Found& b) { return a.atime < b.atime; });
    std::lock_guard<std::mutex> g(m_);
    for (auto& f : found) {
        lru_.push_front(f.ino);
        map_[f.ino] = Entry{f.size, f.mtime, lru_.begin()};
        total_ += f.size;
    }
    while (total_ > limit_ && !lru_.empty()) evict_locked(lru_.back(), "over limit");
    std::string extra;
    if (dropped) extra += ", dropped " + std::to_string(dropped) + " invalid";
    if (ignored) extra += ", ignored " + std::to_string(ignored) + " unexpected";
    logmsg("cache: %s, %zu files, %s used of %s%s", data_dir_.c_str(), map_.size(),
           human(total_).c_str(), human(limit_).c_str(), extra.c_str());
    return true;
}

void Cache::evict_locked(ino_t ino, const char* why) {
    auto it = map_.find(ino);
    if (it == map_.end()) return;
    unlinkat(data_fd_, name(ino).c_str(), 0);
    total_ -= it->second.size;
    lru_.erase(it->second.it);
    logv(1, "evict: ino %s (%s, %s)", name(ino).c_str(), human(it->second.size).c_str(), why);
    map_.erase(it);
}

void Cache::invalidate(const Inode& in, const char* why) {
    if (in.dev != g_root.dev) return;
    std::lock_guard<std::mutex> g(m_);
    evict_locked(in.ino, why);
}

// Free space for a new file of `size` bytes, by entry count and by actual
// free space on the cache filesystem. Called with m_ held.
bool Cache::make_room_locked(uint64_t size) {
    while (total_ + reserved_ + size > limit_ && !lru_.empty())
        evict_locked(lru_.back(), "lru");
    if (total_ + reserved_ + size > limit_) return false;
    for (;;) {
        struct statvfs sv;
        if (fstatvfs(data_fd_, &sv) < 0) return false;
        uint64_t avail = uint64_t(sv.f_bavail) * sv.f_frsize;
        if (avail >= size + reserved_ + g_opt.min_free) return true;
        if (lru_.empty()) return false;
        evict_locked(lru_.back(), "disk space");
    }
}

int Cache::open(Inode& in, struct stat* src_st) {
    if (in.dev != g_root.dev) return -1;
    struct stat st;
    if (fstatat(in.fd, "", &st, AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW) < 0) return -1;
    if (src_st) *src_st = st;
    if (!S_ISREG(st.st_mode) || st.st_size == 0) return -1;
    uint64_t size = st.st_size;
    {
        std::lock_guard<std::mutex> g(m_);
        auto it = map_.find(in.ino);
        if (it != map_.end()) {
            if (it->second.size == size && it->second.mtime == mtime_ns(st)) {
                int fd = openat(data_fd_, name(in.ino).c_str(), O_RDONLY | O_CLOEXEC);
                if (fd >= 0) {
                    lru_.splice(lru_.begin(), lru_, it->second.it);
                    // Record the use in atime so the LRU order survives restarts.
                    struct timespec ts[2] = {{0, UTIME_NOW}, {0, UTIME_OMIT}};
                    futimens(fd, ts);
                    logv(2, "hit: ino %s (%s)", name(in.ino).c_str(), human(size).c_str());
                    return fd;
                }
                evict_locked(in.ino, "unreadable");
            } else {
                evict_locked(in.ino, "source changed");
            }
        }
        if (size > limit_) {
            logv(1, "bypass: ino %s (%s) is larger than the cache",
                   name(in.ino).c_str(), human(size).c_str());
            return -1;
        }
        if (!make_room_locked(size)) {
            logv(1, "bypass: ino %s (%s): no room in the cache",
                   name(in.ino).c_str(), human(size).c_str());
            return -1;
        }
        reserved_ += size;
    }
    // The caller holds in.m, so only one copy of this inode runs at a time.
    int fd = fill(in, st);
    std::lock_guard<std::mutex> g(m_);
    reserved_ -= size;
    if (fd >= 0) {
        lru_.push_front(in.ino);
        map_[in.ino] = Entry{size, mtime_ns(st), lru_.begin()};
        total_ += size;
    }
    return fd;
}

int Cache::copy_data(int src, int dst, uint64_t size) {
    posix_fadvise(src, 0, 0, POSIX_FADV_SEQUENTIAL);
    if (fallocate(dst, 0, 0, size) < 0 && errno != EOPNOTSUPP) return errno;
    const size_t chunk = 64ul << 20;
    bool use_cfr = true;
    uint64_t off = 0;
    while (off < size) {
        size_t want = std::min<uint64_t>(chunk, size - off);
        ssize_t n;
        if (use_cfr) {
            loff_t oi = off, oo = off;
            n = copy_file_range(src, &oi, dst, &oo, want, 0);
            if (n < 0 && (errno == EXDEV || errno == EINVAL || errno == ENOSYS ||
                          errno == EOPNOTSUPP)) {
                use_cfr = false;
                continue;
            }
        } else {
            // sendfile copies in the kernel too; dst offset is its file offset.
            if (lseek(dst, off, SEEK_SET) < 0) return errno;
            off_t oi = off;
            n = sendfile(dst, src, &oi, want);
        }
        if (n < 0) {
            if (errno == EINTR) continue;
            return errno;
        }
        if (n == 0) return EIO;  // source shrank under us
        // Don't keep the HDD pages: the SSD copy is what gets read next.
        posix_fadvise(src, off, n, POSIX_FADV_DONTNEED);
        sync_file_range(dst, off, n, SYNC_FILE_RANGE_WRITE);
        off += n;
        if (g_opt.test_copy_delay_ms) usleep(g_opt.test_copy_delay_ms * 1000);
    }
    return 0;
}

int Cache::fill(Inode& in, const struct stat& st) {
    std::string nm = name(in.ino);
    double t0 = now_s();
    int src = ::open(proc_path(in.fd).c_str(), O_RDONLY | O_CLOEXEC);
    if (src < 0) return -1;
    int tmp = openat(data_fd_, ".", O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);
    if (tmp < 0) {
        logmsg("error: O_TMPFILE in %s: %s", data_dir_.c_str(), strerror(errno));
        close(src);
        return -1;
    }
    int err = copy_data(src, tmp, st.st_size);
    struct stat st2;
    if (!err && (fstat(src, &st2) < 0 || st2.st_size != st.st_size ||
                 mtime_ns(st2) != mtime_ns(st)))
        err = EAGAIN;  // source changed during the copy
    close(src);
    if (!err && !(write_xattr_num(tmp, XA_SIZE, st.st_size) &&
                  write_xattr_num(tmp, XA_MTIME, mtime_ns(st)) &&
                  write_xattr_num(tmp, XA_INO, int64_t(in.ino))))
        err = errno;
    if (!err && fdatasync(tmp) < 0) err = errno;
    if (!err) {
        // Publish atomically: until now the file had no name at all, so a
        // crash at any earlier point leaves nothing behind.
        unlinkat(data_fd_, nm.c_str(), 0);
        if (linkat(AT_FDCWD, proc_path(tmp).c_str(), data_fd_, nm.c_str(),
                   AT_SYMLINK_FOLLOW) < 0)
            err = errno;
    }
    int fd = -1;
    if (!err) {
        fd = openat(data_fd_, nm.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) err = errno;
    }
    close(tmp);
    double dt = now_s() - t0;
    if (err) {
        logmsg("copy failed: ino %s: %s", nm.c_str(), strerror(err));
        if (fd >= 0) close(fd);
        unlinkat(data_fd_, nm.c_str(), 0);
        return -1;
    }
    logv(1, "miss: ino %s (%s) copied in %.1f s (%s/s)", nm.c_str(),
           human(st.st_size).c_str(), dt, human(uint64_t(st.st_size / std::max(dt, 1e-6))).c_str());
    return fd;
}

// ---------------------------------------------------------------------------
// Lookup and inode lifetime

int do_lookup(fuse_ino_t parent, const char* name, fuse_entry_param* e) {
    Inode& p = get_inode(parent);
    memset(e, 0, sizeof *e);
    e->attr_timeout = e->entry_timeout = g_opt.timeout;
    int fd = openat(p.fd, name, O_PATH | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return errno;
    if (fstatat(fd, "", &e->attr, AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW) < 0) {
        int err = errno;
        close(fd);
        return err;
    }
    std::lock_guard<std::mutex> g(g_inodes_mtx);
    auto key = std::make_pair(e->attr.st_dev, e->attr.st_ino);
    Inode* in;
    auto it = g_inodes.find(key);
    if (it != g_inodes.end()) {
        in = it->second;
        close(fd);
    } else {
        in = new Inode;
        in->fd = fd;
        in->dev = e->attr.st_dev;
        in->ino = e->attr.st_ino;
        g_inodes[key] = in;
    }
    in->nlookup++;
    e->ino = reinterpret_cast<fuse_ino_t>(in);
    return 0;
}

void forget_one(fuse_ino_t ino, uint64_t n) {
    if (ino == FUSE_ROOT_ID) return;
    Inode* in = reinterpret_cast<Inode*>(ino);
    std::lock_guard<std::mutex> g(g_inodes_mtx);
    in->nlookup -= std::min(n, in->nlookup);
    if (in->nlookup == 0) {
        g_inodes.erase({in->dev, in->ino});
        close(in->fd);
        delete in;
    }
}

// If `victim` (an O_PATH fd) no longer has any name, drop its cached copy.
void drop_if_gone(int victim) {
    struct stat st;
    if (victim < 0 || fstat(victim, &st) < 0 || st.st_nlink != 0) return;
    Inode tmp;
    tmp.dev = st.st_dev;
    tmp.ino = st.st_ino;
    g_cache.invalidate(tmp, "source deleted");
}

// ---------------------------------------------------------------------------
// Operations

bool has_cap_sys_admin() {
    std::ifstream f("/proc/self/status");
    std::string line;
    while (std::getline(f, line)) {
        if (line.rfind("CapEff:", 0) == 0) {
            unsigned long long caps = strtoull(line.c_str() + 7, nullptr, 16);
            return caps & (1ull << 21);
        }
    }
    return false;
}

void op_init(void*, fuse_conn_info* conn) {
    if (g_opt.no_passthrough) {
        logmsg("passthrough: disabled by --no-passthrough");
    } else if (!has_cap_sys_admin()) {
        logmsg("passthrough: OFF (needs CAP_SYS_ADMIN); reads go through the daemon");
    } else if (!fuse_set_feature_flag(conn, FUSE_CAP_PASSTHROUGH)) {
        logmsg("passthrough: OFF (kernel does not support it)");
    } else {
        g_pt = true;
        logmsg("passthrough: on");
    }
    if (g_pt) {
        fuse_unset_feature_flag(conn, FUSE_CAP_WRITEBACK_CACHE);
        // Lets the rare non-passthrough (direct I/O) handle still be mmapped.
        fuse_set_feature_flag(conn, FUSE_CAP_DIRECT_IO_ALLOW_MMAP);
    }
    fuse_set_feature_flag(conn, FUSE_CAP_SPLICE_WRITE);
    fuse_set_feature_flag(conn, FUSE_CAP_SPLICE_MOVE);
    fuse_set_feature_flag(conn, FUSE_CAP_SPLICE_READ);
}

void op_lookup(fuse_req_t req, fuse_ino_t parent, const char* name) {
    fuse_entry_param e;
    int err = do_lookup(parent, name, &e);
    if (err == ENOENT) {
        // Cache the negative entry for the same time as positive ones.
        memset(&e, 0, sizeof e);
        e.entry_timeout = g_opt.timeout;
        fuse_reply_entry(req, &e);
    } else if (err) {
        fuse_reply_err(req, err);
    } else {
        fuse_reply_entry(req, &e);
    }
}

void op_forget(fuse_req_t req, fuse_ino_t ino, uint64_t nlookup) {
    forget_one(ino, nlookup);
    fuse_reply_none(req);
}

void op_forget_multi(fuse_req_t req, size_t count, fuse_forget_data* forgets) {
    for (size_t i = 0; i < count; i++) forget_one(forgets[i].ino, forgets[i].nlookup);
    fuse_reply_none(req);
}

void op_getattr(fuse_req_t req, fuse_ino_t ino, fuse_file_info*) {
    struct stat st;
    if (fstatat(get_inode(ino).fd, "", &st, AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW) < 0)
        return (void)fuse_reply_err(req, errno);
    fuse_reply_attr(req, &st, g_opt.timeout);
}

void op_setattr(fuse_req_t req, fuse_ino_t ino, struct stat* attr, int valid,
                fuse_file_info* fi) {
    Inode& in = get_inode(ino);
    std::string pp = proc_path(in.fd);
    int res = 0;
    if (valid & FUSE_SET_ATTR_MODE) res = chmod(pp.c_str(), attr->st_mode);
    if (!res && (valid & (FUSE_SET_ATTR_UID | FUSE_SET_ATTR_GID))) {
        uid_t uid = (valid & FUSE_SET_ATTR_UID) ? attr->st_uid : uid_t(-1);
        gid_t gid = (valid & FUSE_SET_ATTR_GID) ? attr->st_gid : gid_t(-1);
        res = fchownat(in.fd, "", uid, gid, AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW);
    }
    if (!res && (valid & FUSE_SET_ATTR_SIZE)) {
        g_cache.invalidate(in, "truncated");
        FileHandle* fh = fi ? get_fh(fi) : nullptr;
        if (fh && fh->writable && fh_fd(fh) >= 0)
            res = ftruncate(fh_fd(fh), attr->st_size);
        else
            res = truncate(pp.c_str(), attr->st_size);
    }
    if (!res && (valid & (FUSE_SET_ATTR_ATIME | FUSE_SET_ATTR_MTIME))) {
        struct timespec tv[2];
        tv[0].tv_nsec = tv[1].tv_nsec = UTIME_OMIT;
        if (valid & FUSE_SET_ATTR_ATIME_NOW) tv[0].tv_nsec = UTIME_NOW;
        else if (valid & FUSE_SET_ATTR_ATIME) tv[0] = attr->st_atim;
        if (valid & FUSE_SET_ATTR_MTIME_NOW) tv[1].tv_nsec = UTIME_NOW;
        else if (valid & FUSE_SET_ATTR_MTIME) tv[1] = attr->st_mtim;
        res = utimensat(AT_FDCWD, pp.c_str(), tv, 0);
    }
    if (res < 0) return (void)fuse_reply_err(req, errno);
    op_getattr(req, ino, fi);
}

void op_readlink(fuse_req_t req, fuse_ino_t ino) {
    char buf[PATH_MAX + 1];
    ssize_t n = readlinkat(get_inode(ino).fd, "", buf, sizeof buf - 1);
    if (n < 0) return (void)fuse_reply_err(req, errno);
    buf[n] = 0;
    fuse_reply_readlink(req, buf);
}

void reply_new_entry(fuse_req_t req, fuse_ino_t parent, const char* name, int res) {
    if (res < 0) return (void)fuse_reply_err(req, errno);
    fuse_entry_param e;
    int err = do_lookup(parent, name, &e);
    if (err) fuse_reply_err(req, err);
    else fuse_reply_entry(req, &e);
}

void op_mknod(fuse_req_t req, fuse_ino_t parent, const char* name, mode_t mode, dev_t rdev) {
    reply_new_entry(req, parent, name, mknodat(get_inode(parent).fd, name, mode, rdev));
}

void op_mkdir(fuse_req_t req, fuse_ino_t parent, const char* name, mode_t mode) {
    reply_new_entry(req, parent, name, mkdirat(get_inode(parent).fd, name, mode));
}

void op_symlink(fuse_req_t req, const char* link, fuse_ino_t parent, const char* name) {
    reply_new_entry(req, parent, name, symlinkat(link, get_inode(parent).fd, name));
}

void op_link(fuse_req_t req, fuse_ino_t ino, fuse_ino_t parent, const char* name) {
    int res = linkat(AT_FDCWD, proc_path(get_inode(ino).fd).c_str(), get_inode(parent).fd,
                     name, AT_SYMLINK_FOLLOW);
    reply_new_entry(req, parent, name, res);
}

void op_unlink(fuse_req_t req, fuse_ino_t parent, const char* name) {
    Inode& p = get_inode(parent);
    int victim = openat(p.fd, name, O_PATH | O_NOFOLLOW | O_CLOEXEC);
    int res = unlinkat(p.fd, name, 0);
    int err = res < 0 ? errno : 0;
    if (!err) drop_if_gone(victim);
    if (victim >= 0) close(victim);
    fuse_reply_err(req, err);
}

void op_rmdir(fuse_req_t req, fuse_ino_t parent, const char* name) {
    int res = unlinkat(get_inode(parent).fd, name, AT_REMOVEDIR);
    fuse_reply_err(req, res < 0 ? errno : 0);
}

void op_rename(fuse_req_t req, fuse_ino_t parent, const char* name, fuse_ino_t newparent,
               const char* newname, unsigned int flags) {
    Inode& p = get_inode(parent);
    Inode& np = get_inode(newparent);
    int victim = openat(np.fd, newname, O_PATH | O_NOFOLLOW | O_CLOEXEC);
    int res = syscall(SYS_renameat2, p.fd, name, np.fd, newname, flags);
    int err = res < 0 ? errno : 0;
    if (!err) drop_if_gone(victim);
    if (victim >= 0) close(victim);
    fuse_reply_err(req, err);
}

// Set up a handle for an open/create of `in`. `created_fd` is the fd that
// create() already opened on the source, or -1.
int attach(fuse_req_t req, Inode& in, int flags, bool wr, int created_fd,
           fuse_file_info* fi) {
    auto fh = std::make_unique<FileHandle>();
    fh->in = &in;
    fh->writable = wr;
    // Opens the source file. With passthrough, the fd may become the backing
    // file every later open of this inode must share, so open it read-write
    // when allowed: then it can serve readers and writers alike.
    int src_acc = flags & O_ACCMODE;
    auto open_source = [&]() -> int {
        if (created_fd >= 0) {
            int fd = created_fd;
            created_fd = -1;
            src_acc = fcntl(fd, F_GETFL) & O_ACCMODE;  // op_create may widen it
            return fd;
        }
        std::string pp = proc_path(in.fd);
        int base = flags & ~(O_ACCMODE | O_APPEND);
        if (g_pt) {
            int fd = ::open(pp.c_str(), base | O_RDWR | O_CLOEXEC);
            if (fd >= 0) { src_acc = O_RDWR; return fd; }
        }
        // A passthrough backing file is shared, so it must not carry one
        // opener's O_APPEND (each handle's own flags still apply).
        return ::open(pp.c_str(), (g_pt ? flags & ~O_APPEND : flags) | O_CLOEXEC);
    };
    auto acc_ok = [&](int acc) {
        return acc == O_RDWR || acc == (wr ? O_WRONLY : O_RDONLY);
    };
    std::unique_lock<std::mutex> lk(in.m);

    // Is the shared SSD backing copy older than the source? This happens when
    // the source changes (through the mount or directly) while an earlier
    // reader still holds the old copy open.
    bool stale = false;
    if (g_pt && in.backing_refs > 0 && in.backing_cache && !wr) {
        struct stat st;
        stale = fstatat(in.fd, "", &st, AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW) < 0 ||
                uint64_t(st.st_size) != in.backing_src_size ||
                mtime_ns(st) != in.backing_src_mtime;
    }

    if (g_pt && in.backing_refs > 0) {
        // While an inode has a passthrough backing file, the kernel fails
        // (EIO) any open of it that does not use that same backing file. So
        // an open the backing file cannot serve correctly is refused:
        //  - a writer while the SSD copy is the backing (writes must reach
        //    the source): ETXTBSY;
        //  - a reader after the source changed, while readers of the old
        //    copy remain: EBUSY, never old data.
        // Both clear once the earlier handles are closed.
        uint64_t ino = in.ino;
        if (in.backing_cache && wr) {
            logmsg("refused: ino %" PRIx64 " opened for write while its cached copy is "
                   "open for reading (ETXTBSY)", uint64_t(ino));
            return ETXTBSY;
        }
        if (stale) {
            logmsg("refused: ino %" PRIx64 " changed while an older cached copy is still "
                   "open (EBUSY)", uint64_t(ino));
            g_cache.invalidate(in, "source changed");
            return EBUSY;
        }
        if (!acc_ok(in.backing_acc)) {
            logmsg("refused: ino %" PRIx64 " already open with an incompatible access mode",
                   uint64_t(ino));
            return wr ? ETXTBSY : EBUSY;
        }
        if (created_fd >= 0) { close(created_fd); created_fd = -1; }
        if ((flags & O_TRUNC) && ftruncate(in.backing_fd, 0) < 0) return errno;
        in.backing_refs++;
        fh->pt = true;
        fh->from_cache = in.backing_cache;
        fi->backing_id = in.backing_id;
    } else {
        int fd = -1;
        struct stat src_st = {};
        if (created_fd < 0 && !wr) {
            fd = g_cache.open(in, &src_st);  // may copy the file to the SSD
            fh->from_cache = fd >= 0;
        }
        if (fd < 0) {
            fd = open_source();
            if (fd < 0) return errno;
        } else {
            src_acc = O_RDONLY;
        }
        int id = 0;
        if (g_pt) {
            id = fuse_passthrough_open(req, fd);
            if (id <= 0) logmsg("warning: passthrough open failed: %s", strerror(errno));
        }
        if (id > 0) {
            in.backing_id = id;
            in.backing_fd = fd;
            in.backing_refs = 1;
            in.backing_cache = fh->from_cache;
            in.backing_acc = src_acc;
            in.backing_src_size = uint64_t(src_st.st_size);
            in.backing_src_mtime = mtime_ns(src_st);
            fh->pt = true;
            fi->backing_id = id;
        } else {
            fh->fd = fd;
            // While passthrough is on, a non-passthrough handle must use
            // direct I/O so it does not block later passthrough opens.
            if (g_pt) fi->direct_io = 1;
        }
    }
    if (created_fd >= 0) close(created_fd);
    if (!wr) fi->noflush = 1;
    fi->fh = reinterpret_cast<uint64_t>(fh.release());
    return 0;
}

void release_handle(FileHandle* fh) {
    Inode& in = *fh->in;
    if (fh->pt) {
        std::lock_guard<std::mutex> g(in.m);
        if (--in.backing_refs == 0) {
            int id = in.backing_id;
            if (ioctl(fuse_session_fd(g_se), FUSE_DEV_IOC_BACKING_CLOSE, &id) < 0)
                logmsg("warning: backing close failed: %s", strerror(errno));
            close(in.backing_fd);
            in.backing_fd = -1;
            in.backing_id = 0;
        }
    } else if (fh->fd >= 0) {
        close(fh->fd);
    }
    if (fh->writable) g_cache.invalidate(in, "written");
    delete fh;
}

void reply_open_or_undo(fuse_req_t req, fuse_file_info* fi, const fuse_entry_param* e) {
    FileHandle* fh = get_fh(fi);
    int res = e ? fuse_reply_create(req, e, fi) : fuse_reply_open(req, fi);
    if (res != 0) {
        // The request was interrupted, so no release will ever come.
        release_handle(fh);
        if (e) forget_one(e->ino, 1);
    }
}

bool is_write_open(int flags) {
    return (flags & O_ACCMODE) != O_RDONLY || (flags & O_TRUNC);
}

void op_open(fuse_req_t req, fuse_ino_t ino, fuse_file_info* fi) {
    Inode& in = get_inode(ino);
    int flags = fi->flags & ~(O_CREAT | O_EXCL | O_NOCTTY | O_NOFOLLOW);
    bool wr = is_write_open(fi->flags);
    if (wr) g_cache.invalidate(in, "opened for write");
    int err = attach(req, in, flags, wr, -1, fi);
    if (err) return (void)fuse_reply_err(req, err);
    reply_open_or_undo(req, fi, nullptr);
}

void op_create(fuse_req_t req, fuse_ino_t parent, const char* name, mode_t mode,
               fuse_file_info* fi) {
    int flags = (fi->flags | O_CREAT) & ~(O_NOFOLLOW | O_NOCTTY);
    // Read-write (allowed on a file we create) so that, as a passthrough
    // backing file, it can also serve later readers.
    int oflags = g_pt ? ((flags & ~(O_ACCMODE | O_APPEND)) | O_RDWR) : flags;
    int fd = openat(get_inode(parent).fd, name, oflags | O_CLOEXEC, mode);
    if (fd < 0 && errno == EACCES && oflags != flags)  // existing file, no read access
        fd = openat(get_inode(parent).fd, name, flags | O_CLOEXEC, mode);
    if (fd < 0) return (void)fuse_reply_err(req, errno);
    fuse_entry_param e;
    int err = do_lookup(parent, name, &e);
    if (err) {
        close(fd);
        return (void)fuse_reply_err(req, err);
    }
    Inode& in = get_inode(e.ino);
    bool wr = is_write_open(fi->flags);
    if (wr) g_cache.invalidate(in, "created");
    err = attach(req, in, flags & ~(O_CREAT | O_EXCL), wr, fd, fi);
    if (err) {
        forget_one(e.ino, 1);
        return (void)fuse_reply_err(req, err);
    }
    reply_open_or_undo(req, fi, &e);
}

void op_release(fuse_req_t req, fuse_ino_t, fuse_file_info* fi) {
    release_handle(get_fh(fi));
    fuse_reply_err(req, 0);
}

void op_flush(fuse_req_t req, fuse_ino_t, fuse_file_info* fi) {
    FileHandle* fh = get_fh(fi);
    int res = 0;
    if (!fh->pt && fh->fd >= 0) res = close(dup(fh->fd));
    fuse_reply_err(req, res < 0 ? errno : 0);
}

void op_fsync(fuse_req_t req, fuse_ino_t, int datasync, fuse_file_info* fi) {
    int fd = fh_fd(get_fh(fi));
    int res = datasync ? fdatasync(fd) : fsync(fd);
    fuse_reply_err(req, res < 0 ? errno : 0);
}

void op_read(fuse_req_t req, fuse_ino_t, size_t size, off_t off, fuse_file_info* fi) {
    fuse_bufvec buf = FUSE_BUFVEC_INIT(size);
    buf.buf[0].flags = fuse_buf_flags(FUSE_BUF_IS_FD | FUSE_BUF_FD_SEEK);
    buf.buf[0].fd = fh_fd(get_fh(fi));
    buf.buf[0].pos = off;
    fuse_reply_data(req, &buf, FUSE_BUF_SPLICE_MOVE);
}

void op_write_buf(fuse_req_t req, fuse_ino_t, fuse_bufvec* in_buf, off_t off,
                  fuse_file_info* fi) {
    fuse_bufvec out = FUSE_BUFVEC_INIT(fuse_buf_size(in_buf));
    out.buf[0].flags = fuse_buf_flags(FUSE_BUF_IS_FD | FUSE_BUF_FD_SEEK);
    out.buf[0].fd = fh_fd(get_fh(fi));
    out.buf[0].pos = off;
    ssize_t res = fuse_buf_copy(&out, in_buf, fuse_buf_copy_flags(0));
    if (res < 0) fuse_reply_err(req, int(-res));
    else fuse_reply_write(req, size_t(res));
}

void op_fallocate(fuse_req_t req, fuse_ino_t, int mode, off_t off, off_t len,
                  fuse_file_info* fi) {
    int res = fallocate(fh_fd(get_fh(fi)), mode, off, len);
    fuse_reply_err(req, res < 0 ? errno : 0);
}

void op_lseek(fuse_req_t req, fuse_ino_t, off_t off, int whence, fuse_file_info* fi) {
    off_t res = lseek(fh_fd(get_fh(fi)), off, whence);
    if (res < 0) fuse_reply_err(req, errno);
    else fuse_reply_lseek(req, res);
}

struct DirHandle {
    DIR* dp = nullptr;
    off_t offset = 0;
    dirent* entry = nullptr;
};

void op_opendir(fuse_req_t req, fuse_ino_t ino, fuse_file_info* fi) {
    int fd = openat(get_inode(ino).fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return (void)fuse_reply_err(req, errno);
    auto* d = new DirHandle;
    d->dp = fdopendir(fd);
    if (!d->dp) {
        int err = errno;
        close(fd);
        delete d;
        return (void)fuse_reply_err(req, err);
    }
    fi->fh = reinterpret_cast<uint64_t>(d);
    fi->cache_readdir = 1;
    fi->keep_cache = 1;
    fuse_reply_open(req, fi);
}

void op_readdir(fuse_req_t req, fuse_ino_t, size_t size, off_t offset, fuse_file_info* fi) {
    auto* d = reinterpret_cast<DirHandle*>(fi->fh);
    std::vector<char> buf(size);
    size_t rem = size;
    char* p = buf.data();
    if (offset != d->offset) {
        seekdir(d->dp, offset);
        d->entry = nullptr;
        d->offset = offset;
    }
    int err = 0;
    for (;;) {
        if (!d->entry) {
            errno = 0;
            d->entry = readdir(d->dp);
            if (!d->entry) {
                err = errno;
                break;
            }
        }
        struct stat st = {};
        st.st_ino = d->entry->d_ino;
        st.st_mode = d->entry->d_type << 12;
        off_t next = d->entry->d_off;
        size_t n = fuse_add_direntry(req, p, rem, d->entry->d_name, &st, next);
        if (n > rem) break;
        p += n;
        rem -= n;
        d->entry = nullptr;
        d->offset = next;
    }
    if (err && rem == size) fuse_reply_err(req, err);
    else fuse_reply_buf(req, buf.data(), size - rem);
}

void op_releasedir(fuse_req_t req, fuse_ino_t, fuse_file_info* fi) {
    auto* d = reinterpret_cast<DirHandle*>(fi->fh);
    closedir(d->dp);
    delete d;
    fuse_reply_err(req, 0);
}

void op_fsyncdir(fuse_req_t req, fuse_ino_t, int datasync, fuse_file_info* fi) {
    int fd = dirfd(reinterpret_cast<DirHandle*>(fi->fh)->dp);
    int res = datasync ? fdatasync(fd) : fsync(fd);
    fuse_reply_err(req, res < 0 ? errno : 0);
}

void op_statfs(fuse_req_t req, fuse_ino_t ino) {
    struct statvfs sv;
    if (fstatvfs(get_inode(ino).fd, &sv) < 0) return (void)fuse_reply_err(req, errno);
    fuse_reply_statfs(req, &sv);
}

// ---------------------------------------------------------------------------
// Startup

void sd_notify_ready() {
    const char* path = getenv("NOTIFY_SOCKET");
    if (!path || !*path) return;
    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return;
    sockaddr_un sa = {};
    sa.sun_family = AF_UNIX;
    size_t len = strlen(path);
    if (len >= sizeof sa.sun_path) { close(fd); return; }
    memcpy(sa.sun_path, path, len);
    if (sa.sun_path[0] == '@') sa.sun_path[0] = 0;  // abstract socket
    const char msg[] = "READY=1";
    sendto(fd, msg, sizeof msg - 1, 0, reinterpret_cast<sockaddr*>(&sa),
           socklen_t(offsetof(sockaddr_un, sun_path) + len));
    close(fd);
}

bool parse_size(const char* s, uint64_t* out) {
    char* end;
    errno = 0;
    double v = strtod(s, &end);
    if (errno || end == s || v < 0) return false;
    uint64_t mul = 1;
    switch (*end) {
        case 0: break;
        case 'k': case 'K': mul = 1ull << 10; ++end; break;
        case 'm': case 'M': mul = 1ull << 20; ++end; break;
        case 'g': case 'G': mul = 1ull << 30; ++end; break;
        case 't': case 'T': mul = 1ull << 40; ++end; break;
        default: return false;
    }
    if (*end == 'i' || *end == 'I') ++end;
    if (*end == 'b' || *end == 'B') ++end;
    if (*end) return false;
    *out = uint64_t(v * double(mul));
    return true;
}

void usage(const char* prog) {
    fprintf(stderr,
            "usage: %s [options] <source> <mountpoint>\n"
            "\n"
            "  --cache-dir DIR        SSD cache directory (required)\n"
            "  --cache-max-size SIZE  cache size limit, e.g. 280G (required)\n"
            "  --min-free SIZE        keep this much free on the cache fs (default 1G)\n"
            "  --timeout SECONDS      kernel attribute/entry cache timeout (default 10)\n"
            "  --threads N            max worker threads (default 64)\n"
            "  --no-passthrough       never use FUSE passthrough\n"
            "  -o OPTS                FUSE mount options, e.g. allow_other\n"
            "  -v, --verbose          log cache misses and evictions; twice (-vv)\n"
            "                         also log every cache hit\n"
            "  -d, --debug            FUSE debug output\n",
            prog);
}

bool parse_args(int argc, char** argv) {
    enum { CACHE_DIR = 1000, CACHE_MAX, MIN_FREE, TIMEOUT, THREADS, NO_PT, COPY_DELAY };
    static const option longopts[] = {
        {"cache-dir", required_argument, nullptr, CACHE_DIR},
        {"cache-max-size", required_argument, nullptr, CACHE_MAX},
        {"min-free", required_argument, nullptr, MIN_FREE},
        {"timeout", required_argument, nullptr, TIMEOUT},
        {"threads", required_argument, nullptr, THREADS},
        {"no-passthrough", no_argument, nullptr, NO_PT},
        {"test-copy-delay-ms", required_argument, nullptr, COPY_DELAY},
        {"debug", no_argument, nullptr, 'd'},
        {"verbose", no_argument, nullptr, 'v'},
        {"help", no_argument, nullptr, 'h'},
        {nullptr, 0, nullptr, 0},
    };
    int c;
    while ((c = getopt_long(argc, argv, "o:dfhv", longopts, nullptr)) != -1) {
        switch (c) {
            case CACHE_DIR: g_opt.cache_dir = optarg; break;
            case CACHE_MAX:
                if (!parse_size(optarg, &g_opt.cache_max)) return false;
                break;
            case MIN_FREE:
                if (!parse_size(optarg, &g_opt.min_free)) return false;
                break;
            case TIMEOUT: g_opt.timeout = atof(optarg); break;
            case THREADS: g_opt.max_threads = unsigned(atoi(optarg)); break;
            case NO_PT: g_opt.no_passthrough = true; break;
            case COPY_DELAY: g_opt.test_copy_delay_ms = unsigned(atoi(optarg)); break;
            case 'o':
                if (!g_opt.fuse_opts.empty()) g_opt.fuse_opts += ",";
                g_opt.fuse_opts += optarg;
                break;
            case 'd': g_opt.debug = true; break;
            case 'v': g_opt.verbose++; break;
            case 'f': break;  // always foreground
            default: return false;
        }
    }
    if (argc - optind != 2) return false;
    g_opt.source = argv[optind];
    g_opt.mountpoint = argv[optind + 1];
    return !g_opt.cache_dir.empty() && g_opt.cache_max > 0;
}

// True if `a` is `b` or inside it (both canonical paths).
bool path_within(const std::string& a, const std::string& b) {
    return a == b || (a.size() > b.size() && a.compare(0, b.size(), b) == 0 &&
                      (b == "/" || a[b.size()] == '/'));
}

std::string canon(const std::string& p) {
    char* r = realpath(p.c_str(), nullptr);
    if (!r) return p;
    std::string s = r;
    free(r);
    return s;
}

// The cache must not overlap the source tree or the mountpoint.
bool check_paths() {
    // The cache dir may not exist yet: resolve its parent.
    std::string c = g_opt.cache_dir;
    while (c.size() > 1 && c.back() == '/') c.pop_back();
    std::string cc = canon(c);
    if (access(c.c_str(), F_OK) < 0) {
        size_t sl = c.rfind('/');
        std::string parent = sl == std::string::npos ? "." : sl == 0 ? "/" : c.substr(0, sl);
        cc = canon(parent) + "/" + c.substr(sl == std::string::npos ? 0 : sl + 1);
    }
    std::string sc = canon(g_opt.source), mc = canon(g_opt.mountpoint);
    for (auto& [other, what] : {std::pair{sc, "source"}, std::pair{mc, "mountpoint"}}) {
        if (path_within(cc, other) || path_within(other, cc)) {
            logmsg("error: cache dir %s overlaps the %s %s", cc.c_str(), what, other.c_str());
            return false;
        }
    }
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    setvbuf(stderr, nullptr, _IOLBF, 0);
    if (!parse_args(argc, argv)) {
        usage(argv[0]);
        return 2;
    }
    umask(0);

    g_root.fd = open(g_opt.source.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC);
    struct stat st;
    if (g_root.fd < 0 || fstat(g_root.fd, &st) < 0) {
        logmsg("error: cannot open source %s: %s", g_opt.source.c_str(), strerror(errno));
        return 1;
    }
    if (!check_paths()) return 1;
    g_root.dev = st.st_dev;
    g_root.ino = st.st_ino;
    g_root.nlookup = 2;
    logmsg("source: %s", g_opt.source.c_str());
    if (!g_cache.init(g_opt.cache_dir, g_opt.cache_max)) return 1;

    fuse_lowlevel_ops ops = {};
    ops.init = op_init;
    ops.lookup = op_lookup;
    ops.forget = op_forget;
    ops.forget_multi = op_forget_multi;
    ops.getattr = op_getattr;
    ops.setattr = op_setattr;
    ops.readlink = op_readlink;
    ops.mknod = op_mknod;
    ops.mkdir = op_mkdir;
    ops.symlink = op_symlink;
    ops.link = op_link;
    ops.unlink = op_unlink;
    ops.rmdir = op_rmdir;
    ops.rename = op_rename;
    ops.open = op_open;
    ops.create = op_create;
    ops.release = op_release;
    ops.flush = op_flush;
    ops.fsync = op_fsync;
    ops.read = op_read;
    ops.write_buf = op_write_buf;
    ops.fallocate = op_fallocate;
    ops.lseek = op_lseek;
    ops.opendir = op_opendir;
    ops.readdir = op_readdir;
    ops.releasedir = op_releasedir;
    ops.fsyncdir = op_fsyncdir;
    ops.statfs = op_statfs;

    std::string mopts = "default_permissions,fsname=" + g_opt.source + ",subtype=ssdcachefs";
    if (!g_opt.fuse_opts.empty()) mopts += "," + g_opt.fuse_opts;
    std::vector<const char*> fargv = {argv[0], "-o", mopts.c_str()};
    if (g_opt.debug) fargv.push_back("-d");
    fuse_args args = FUSE_ARGS_INIT(int(fargv.size()), const_cast<char**>(fargv.data()));

    g_se = fuse_session_new(&args, &ops, sizeof ops, nullptr);
    if (!g_se) return 1;
    int ret = 1;
    if (fuse_set_signal_handlers(g_se) == 0) {
        if (fuse_session_mount(g_se, g_opt.mountpoint.c_str()) == 0) {
            logmsg("mounted on %s", g_opt.mountpoint.c_str());
            sd_notify_ready();
            fuse_loop_config* cfg = fuse_loop_cfg_create();
            fuse_loop_cfg_set_max_threads(cfg, g_opt.max_threads);
            ret = fuse_session_loop_mt(g_se, cfg);
            fuse_loop_cfg_destroy(cfg);
            fuse_session_unmount(g_se);
            logmsg("unmounted");
        }
        fuse_remove_signal_handlers(g_se);
    }
    fuse_session_destroy(g_se);
    return ret < 0 ? 1 : 0;
}
