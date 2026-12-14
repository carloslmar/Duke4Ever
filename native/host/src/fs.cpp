#include "fs.h"
#include "common.h"
#include <algorithm>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <vector>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#ifdef _WIN32
#include <io.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace fsys = std::filesystem;

namespace gfs {
namespace {
// Linux (ARM) open flags
constexpr int L_WRONLY = 1, L_RDWR = 2, L_CREAT = 0x40, L_EXCL = 0x80, L_TRUNC = 0x200, L_APPEND = 0x400,
              L_DIRECTORY = 0x4000;

enum class Kind { File, Dir, Null, Random, Out, Err, In };
struct DirEnt { std::string name; bool dir; uint64_t ino; };
struct File {
    Kind kind;
    int h = -1;  // host CRT fd
    std::string gpath;
    int flags = 0;
    std::vector<DirEnt> ents;
    size_t dpos = 0;
    ~File() {
        if (h >= 0) {
#ifdef _WIN32
            _close(h);
#else
            ::close(h);
#endif
        }
    }
};

fsys::path g_root, g_home, g_tmp;
std::string g_cwd = "/";
std::recursive_mutex g_lock;
std::map<int, std::shared_ptr<File>> g_fds;

uint64_t ino_of(const std::string& p) {
    uint64_t h = 1469598103934665603ull;  // FNV-1a, stable across runs
    for (unsigned char c : p) { h ^= c; h *= 1099511628211ull; }
    return h | 1;
}

std::shared_ptr<File> get(int fd) {
    std::lock_guard g(g_lock);
    auto it = g_fds.find(fd);
    return it == g_fds.end() ? nullptr : it->second;
}

int install(std::shared_ptr<File> f, int min_fd = 0) {
    std::lock_guard g(g_lock);
    int fd = std::max(min_fd, 0);
    while (g_fds.count(fd)) fd++;
    g_fds[fd] = std::move(f);
    return fd;
}

bool host_stat(const fsys::path& p, Stat& st) {
    std::error_code ec;
    auto s = fsys::status(p, ec);
    if (ec || !fsys::exists(s)) return false;
    st.is_dir = fsys::is_directory(s);
    st.size = st.is_dir ? 4096 : fsys::file_size(p, ec);
    auto t = fsys::last_write_time(p, ec);
    if (!ec) {
        auto sys = std::chrono::system_clock::now() + std::chrono::duration_cast<std::chrono::system_clock::duration>(
                                                          t - fsys::file_time_type::clock::now());
        st.mtime = std::chrono::duration_cast<std::chrono::seconds>(sys.time_since_epoch()).count();
    }
    return true;
}

int host_errno(int e) {
    switch (e) {
    case ENOENT: return lx::L_ENOENT;
    case EACCES: return lx::L_EACCES;
    case EEXIST: return lx::L_EEXIST;
    case EISDIR: return lx::L_EISDIR;
    case ENOTDIR: return lx::L_ENOTDIR;
    case EMFILE: return lx::L_EMFILE;
    case ENOSPC: return lx::L_ENOSPC;
    case EINVAL: return lx::L_EINVAL;
    default: return lx::L_EIO;
    }
}
}  // namespace

void init(const fsys::path& root, const fsys::path& home, const fsys::path& tmp) {
    g_root = root; g_home = home; g_tmp = tmp;
    std::error_code ec;
    fsys::create_directories(g_home, ec);
    fsys::create_directories(g_tmp, ec);
    g_fds[0] = std::make_shared<File>(File{Kind::In});
    g_fds[1] = std::make_shared<File>(File{Kind::Out});
    g_fds[2] = std::make_shared<File>(File{Kind::Err});
}
const fsys::path& rootfs() { return g_root; }

std::string getcwd() { std::lock_guard g(g_lock); return g_cwd; }

std::string resolve(int dirfd, const char* path) {
    std::string base;
    if (path[0] != '/') {
        if (dirfd == lx::L_AT_FDCWD) base = getcwd();
        else if (auto f = get(dirfd)) base = f->gpath;
        else base = "/";
    }
    std::string full = base + "/" + path;
    std::vector<std::string> parts;
    size_t i = 0;
    while (i <= full.size()) {
        size_t j = full.find('/', i);
        if (j == std::string::npos) j = full.size();
        std::string c = full.substr(i, j - i);
        if (c == "..") { if (!parts.empty()) parts.pop_back(); }
        else if (!c.empty() && c != ".") parts.push_back(c);
        i = j + 1;
    }
    std::string out;
    for (auto& p : parts) out += "/" + p;
    return out.empty() ? "/" : out;
}

static bool under(const std::string& p, const char* pre, std::string& rest) {
    size_t n = std::strlen(pre);
    if (p.compare(0, n, pre) != 0 || (p.size() > n && p[n] != '/')) return false;
    rest = p.size() > n ? p.substr(n + 1) : "";
    return true;
}

fsys::path host_path(const std::string& gpath) {
    std::string rest;
    fsys::path base = g_root;
    if (under(gpath, "/home", rest)) base = g_home;
    else if (under(gpath, "/tmp", rest)) base = g_tmp;
    else rest = gpath.size() > 1 ? gpath.substr(1) : "";
    return rest.empty() ? base : base / u8p(rest);
}

static Kind special(const std::string& g) {
    if (g == "/dev/null" || g == "/dev/zero") return Kind::Null;
    if (g == "/dev/urandom" || g == "/dev/random") return Kind::Random;
    if (g == "/dev/stdout") return Kind::Out;
    if (g == "/dev/stderr") return Kind::Err;
    return Kind::File;
}

int open(int dirfd, const char* path, int flags, int mode) {
    std::string g = resolve(dirfd, path);
    Kind k = special(g);
    if (k != Kind::File) {
        auto f = std::make_shared<File>();
        f->kind = k; f->gpath = g; f->flags = flags;
        return install(f);
    }
    if (g.compare(0, 6, "/proc/") == 0 || g.compare(0, 5, "/sys/") == 0 || g.compare(0, 5, "/dev/") == 0)
        return -lx::L_ENOENT;
    fsys::path hp = host_path(g);
    Stat st;
    bool exists = host_stat(hp, st);
    if (exists && st.is_dir) {
        if ((flags & 3) != 0) return -lx::L_EISDIR;
        auto f = std::make_shared<File>();
        f->kind = Kind::Dir; f->gpath = g; f->flags = flags;
        f->ents.push_back({".", true, ino_of(g)});
        f->ents.push_back({"..", true, ino_of(g + "/..")});
        std::error_code ec;
        for (auto& e : fsys::directory_iterator(hp, ec)) {
            std::string name = pstr(e.path().filename());
            f->ents.push_back({name, e.is_directory(ec), ino_of(g + "/" + name)});
        }
        return install(f);
    }
    if (flags & L_DIRECTORY) return exists ? -lx::L_ENOTDIR : -lx::L_ENOENT;
    if (!exists && !(flags & L_CREAT)) return -lx::L_ENOENT;
    if (exists && (flags & L_CREAT) && (flags & L_EXCL)) return -lx::L_EEXIST;
    int hf = 0;
    switch (flags & 3) { case L_WRONLY: hf = O_WRONLY; break; case L_RDWR: hf = O_RDWR; break; default: hf = O_RDONLY; }
    if (flags & L_CREAT) hf |= O_CREAT;
    if (flags & L_TRUNC) hf |= O_TRUNC;
    if (flags & L_APPEND) hf |= O_APPEND;
#ifdef _WIN32
    int h = _wopen(hp.wstring().c_str(), hf | _O_BINARY | _O_NOINHERIT, _S_IREAD | _S_IWRITE);
#else
    int h = ::open(hp.c_str(), hf | O_CLOEXEC, mode ? mode : 0644);
#endif
    if (h < 0) return -host_errno(errno);
    auto f = std::make_shared<File>();
    f->kind = Kind::File; f->h = h; f->gpath = g; f->flags = flags;
    return install(f);
}

int close(int fd) {
    std::lock_guard g(g_lock);
    return g_fds.erase(fd) ? 0 : -lx::L_EBADF;
}

bool valid(int fd) { return get(fd) != nullptr; }

int64_t read(int fd, void* buf, uint32_t n) {
    auto f = get(fd);
    if (!f) return -lx::L_EBADF;
    switch (f->kind) {
    case Kind::Null: case Kind::In: return 0;
    case Kind::Random: {
        static std::mt19937 rng{std::random_device{}()};
        for (uint32_t i = 0; i < n; i++) static_cast<uint8_t*>(buf)[i] = uint8_t(rng());
        return n;
    }
    case Kind::Dir: return -lx::L_EISDIR;
    case Kind::Out: case Kind::Err: return -lx::L_EBADF;
    case Kind::File: break;
    }
#ifdef _WIN32
    int r = _read(f->h, buf, n);
#else
    ssize_t r = ::read(f->h, buf, n);
#endif
    return r < 0 ? -host_errno(errno) : r;
}

int64_t write(int fd, const void* buf, uint32_t n) {
    auto f = get(fd);
    if (!f) return -lx::L_EBADF;
    switch (f->kind) {
    case Kind::Null: case Kind::Random: return n;
    case Kind::Out: case Kind::Err: {
        std::string s(static_cast<const char*>(buf), n);
        while (!s.empty() && s.back() == '\n') s.pop_back();
        if (!s.empty()) logf("%s", s.c_str());
        return n;
    }
    case Kind::Dir: case Kind::In: return -lx::L_EBADF;
    case Kind::File: break;
    }
#ifdef _WIN32
    int r = _write(f->h, buf, n);
#else
    ssize_t r = ::write(f->h, buf, n);
#endif
    return r < 0 ? -host_errno(errno) : r;
}

int64_t lseek(int fd, int64_t off, int whence) {
    auto f = get(fd);
    if (!f) return -lx::L_EBADF;
    if (f->kind == Kind::Dir) {
        if (whence == 0 && off == 0) { f->dpos = 0; return 0; }
        return -lx::L_EINVAL;
    }
    if (f->kind != Kind::File) return -lx::L_ESPIPE;
#ifdef _WIN32
    int64_t r = _lseeki64(f->h, off, whence);
#else
    int64_t r = ::lseek(f->h, off, whence);
#endif
    return r < 0 ? -lx::L_EINVAL : r;
}

int64_t pread(int fd, void* buf, uint32_t n, int64_t off) {
    auto f = get(fd);
    if (!f || f->kind != Kind::File) return f ? -lx::L_ESPIPE : -lx::L_EBADF;
    std::lock_guard g(g_lock);  // emulate pread with seek+read under the lock
    int64_t cur = lseek(fd, 0, 1);
    if (lseek(fd, off, 0) < 0) return -lx::L_EINVAL;
    int64_t r = read(fd, buf, n);
    lseek(fd, cur, 0);
    return r;
}

int fstat(int fd, Stat& st) {
    auto f = get(fd);
    if (!f) return -lx::L_EBADF;
    st = Stat{};
    st.ino = ino_of(f->gpath);
    switch (f->kind) {
    case Kind::Dir: st.is_dir = true; st.size = 4096; return 0;
    case Kind::File: break;
    default: st.is_chr = true; return 0;
    }
#ifdef _WIN32
    struct _stat64 s;
    if (_fstat64(f->h, &s) != 0) return -lx::L_EIO;
#else
    struct stat s;
    if (::fstat(f->h, &s) != 0) return -lx::L_EIO;
#endif
    st.size = s.st_size;
    st.mtime = s.st_mtime;
    return 0;
}

int stat(int dirfd, const char* path, Stat& st, bool empty_is_fd) {
    if (empty_is_fd && (!path || !*path)) return fstat(dirfd, st);
    std::string g = resolve(dirfd, path);
    st = Stat{};
    st.ino = ino_of(g);
    if (special(g) != Kind::File) { st.is_chr = true; return 0; }
    if (g.compare(0, 6, "/proc/") == 0 || g.compare(0, 5, "/sys/") == 0) return -lx::L_ENOENT;
    return host_stat(host_path(g), st) ? 0 : -lx::L_ENOENT;
}

int access(int dirfd, const char* path) {
    Stat st;
    return stat(dirfd, path, st, false);
}

int getdents64(int fd, uint8_t* buf, uint32_t n) {
    auto f = get(fd);
    if (!f) return -lx::L_EBADF;
    if (f->kind != Kind::Dir) return -lx::L_ENOTDIR;
    uint32_t used = 0;
    while (f->dpos < f->ents.size()) {
        auto& e = f->ents[f->dpos];
        uint32_t reclen = (19 + uint32_t(e.name.size()) + 1 + 7) & ~7u;
        if (used + reclen > n) break;
        uint8_t* p = buf + used;
        std::memset(p, 0, reclen);
        uint64_t ino = e.ino, off = f->dpos + 1;
        std::memcpy(p, &ino, 8);
        std::memcpy(p + 8, &off, 8);
        uint16_t rl = uint16_t(reclen);
        std::memcpy(p + 16, &rl, 2);
        p[18] = e.dir ? 4 : 8;  // DT_DIR / DT_REG
        std::memcpy(p + 19, e.name.c_str(), e.name.size() + 1);
        used += reclen;
        f->dpos++;
    }
    if (used == 0 && f->dpos < f->ents.size()) return -lx::L_EINVAL;
    return int(used);
}

int dup(int fd, int min_fd) {
    auto f = get(fd);
    if (!f) return -lx::L_EBADF;
    if (f->kind == Kind::File) {
        // Give the duplicate its own host descriptor so close() on either is independent.
#ifdef _WIN32
        int h = _dup(f->h);
#else
        int h = ::dup(f->h);
#endif
        auto nf = std::make_shared<File>(File{Kind::File, h, f->gpath, f->flags});
        return install(nf, min_fd);
    }
    return install(f, min_fd);
}

int dup2(int fd, int nfd) {
    if (fd == nfd) return valid(fd) ? nfd : -lx::L_EBADF;
    auto f = get(fd);
    if (!f) return -lx::L_EBADF;
    std::lock_guard g(g_lock);
    g_fds.erase(nfd);
    int d = dup(fd, nfd);
    return d;
}

int fcntl_getfl(int fd) { auto f = get(fd); return f ? f->flags : -lx::L_EBADF; }

int mkdir(int dirfd, const char* path) {
    std::string g = resolve(dirfd, path);
    std::error_code ec;
    auto hp = host_path(g);
    if (fsys::exists(hp, ec)) return -lx::L_EEXIST;
    if (!fsys::exists(hp.parent_path(), ec)) return -lx::L_ENOENT;
    return fsys::create_directory(hp, ec) ? 0 : -lx::L_EACCES;
}

int unlink(int dirfd, const char* path, bool dir) {
    std::string g = resolve(dirfd, path);
    std::error_code ec;
    auto hp = host_path(g);
    Stat st;
    if (!host_stat(hp, st)) return -lx::L_ENOENT;
    if (st.is_dir != dir) return dir ? -lx::L_ENOTDIR : -lx::L_EISDIR;
    return fsys::remove(hp, ec) ? 0 : (dir ? -lx::L_ENOTEMPTY : -lx::L_EACCES);
}

int rename(int ofd, const char* op, int nfd, const char* np) {
    std::error_code ec;
    auto a = host_path(resolve(ofd, op)), b = host_path(resolve(nfd, np));
    if (!fsys::exists(a, ec)) return -lx::L_ENOENT;
    fsys::rename(a, b, ec);  // replaces an existing target, like POSIX rename
    return ec ? -lx::L_EACCES : 0;
}

int readlink(int dirfd, const char* path, char* buf, uint32_t n) {
    std::string g = resolve(dirfd, path);
    std::string target;
    if (g == "/proc/self/exe") target = "/uranium/RigelEngine";
    else return -lx::L_EINVAL;
    uint32_t len = std::min<uint32_t>(n, uint32_t(target.size()));
    std::memcpy(buf, target.data(), len);
    return int(len);
}

int chdir(const char* path) {
    std::string g = resolve(lx::L_AT_FDCWD, path);
    Stat st;
    if (!host_stat(host_path(g), st)) return -lx::L_ENOENT;
    if (!st.is_dir) return -lx::L_ENOTDIR;
    std::lock_guard l(g_lock);
    g_cwd = g;
    return 0;
}

int ftruncate(int fd, int64_t len) {
    auto f = get(fd);
    if (!f || f->kind != Kind::File) return -lx::L_EBADF;
#ifdef _WIN32
    return _chsize_s(f->h, len) == 0 ? 0 : -lx::L_EIO;
#else
    return ::ftruncate(f->h, len) == 0 ? 0 : -lx::L_EIO;
#endif
}

int fsync(int fd) {
    auto f = get(fd);
    if (!f) return -lx::L_EBADF;
    if (f->kind != Kind::File) return 0;
#ifdef _WIN32
    _commit(f->h);
#else
    ::fsync(f->h);
#endif
    return 0;
}
}  // namespace gfs
