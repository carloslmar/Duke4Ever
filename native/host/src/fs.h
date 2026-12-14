// Guest filesystem view and file descriptor table.
#pragma once
#include <cstdint>
#include <filesystem>
#include <string>

// UTF-8 std::string from a path (C++20 u8string returns char8_t).
inline std::filesystem::path u8p(const std::string& s) { return std::filesystem::path(std::u8string(s.begin(), s.end())); }
inline std::string pstr(const std::filesystem::path& p) { auto u = p.u8string(); return std::string(u.begin(), u.end()); }

namespace gfs {
void init(const std::filesystem::path& rootfs, const std::filesystem::path& home, const std::filesystem::path& tmp);
const std::filesystem::path& rootfs();

// Resolve a guest path (relative to dirfd/cwd) to a normalized absolute guest path.
std::string resolve(int dirfd, const char* path);
std::filesystem::path host_path(const std::string& gpath);

struct Stat {
    bool is_dir = false, is_chr = false;
    uint64_t size = 0, ino = 0;
    int64_t mtime = 0;
};

int open(int dirfd, const char* path, int flags, int mode);
int close(int fd);
int64_t read(int fd, void* buf, uint32_t n);
int64_t write(int fd, const void* buf, uint32_t n);
int64_t pread(int fd, void* buf, uint32_t n, int64_t off);
int64_t lseek(int fd, int64_t off, int whence);
int fstat(int fd, Stat& st);
int stat(int dirfd, const char* path, Stat& st, bool empty_path_is_fd);
int getdents64(int fd, uint8_t* buf, uint32_t n);
int dup(int fd, int min_fd = 0);
int dup2(int fd, int nfd);
int fcntl_getfl(int fd);
bool valid(int fd);
int access(int dirfd, const char* path);
int mkdir(int dirfd, const char* path);
int unlink(int dirfd, const char* path, bool dir);
int rename(int ofd, const char* op, int nfd, const char* np);
int readlink(int dirfd, const char* path, char* buf, uint32_t n);
int chdir(const char* path);
std::string getcwd();
int ftruncate(int fd, int64_t len);
int fsync(int fd);
}  // namespace gfs

// Linux errno values used by the runtime.
namespace lx {
enum {
    L_EPERM = 1, L_ENOENT = 2, L_EINTR = 4, L_EIO = 5, L_EBADF = 9, L_EAGAIN = 11, L_ENOMEM = 12, L_EACCES = 13, L_EFAULT = 14,
    L_EEXIST = 17, L_EXDEV = 18, L_ENOTDIR = 20, L_EISDIR = 21, L_EINVAL = 22, L_EMFILE = 24, L_ENOTTY = 25, L_ENOSPC = 28,
    L_ESPIPE = 29, L_ERANGE = 34, L_ENOSYS = 38, L_ENOTEMPTY = 39, L_ENODATA = 61, L_EAFNOSUPPORT = 97, L_ETIMEDOUT = 110,
};
constexpr int L_AT_FDCWD = -100;
}
