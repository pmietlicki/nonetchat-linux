#include "monitor_recording_file.h"

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <filesystem>
#include <utility>

namespace nonet {
namespace {
bool Valid(const std::string& value, std::size_t size, const char* alphabet) {
  return value.size() == size && value.find_first_not_of(alphabet) == std::string::npos;
}
bool Same(const struct stat& a, const struct stat& b) {
  return a.st_dev == b.st_dev && a.st_ino == b.st_ino &&
      a.st_uid == ::geteuid() && b.st_uid == ::geteuid();
}
bool Regular(const struct stat& info) {
  return S_ISREG(info.st_mode) && info.st_nlink == 1;
}
bool LocalRoot(const std::string& root) {
  if (root.empty() || root.front() != '/' || root.back() == '/' ||
      root.find('\0') != std::string::npos) return false;
  const std::filesystem::path path(root);
  return path.lexically_normal().string() == root &&
      std::none_of(path.begin(), path.end(), [](const auto& part) { return part == ".."; });
}
}  // namespace

MonitorRecordingFile::Calls::Calls()
    : write([](int fd, const void* data, std::size_t size, off_t at) {
        return ::pwrite(fd, data, size, at);
      }), read([](int fd, void* data, std::size_t size, off_t at) {
        return ::pread(fd, data, size, at);
      }), sync([](int fd) { return ::fsync(fd); }),
      close([](int fd) { return ::close(fd); }),
      duplicate([](int fd) { return ::fcntl(fd, F_DUPFD_CLOEXEC, 3); }) {}

MonitorRecordingFile::MonitorRecordingFile(std::string support, std::string account,
    std::string id, std::string binding, MonitorRecordingContainer container,
    bool input, std::uint64_t budget, int ownership, Calls calls)
    : support_(std::move(support)), account_(std::move(account)), id_(std::move(id)),
      binding_(std::move(binding)), container_(container), input_(input), budget_(budget),
      borrowed_ownership_(ownership), calls_(std::move(calls)) {}
MonitorRecordingFile::~MonitorRecordingFile() { Finish(false); }
bool MonitorRecordingFile::Fail() noexcept { failed_ = true; return false; }
void MonitorRecordingFile::CloseOnce(int fd) noexcept {
  try { if (calls_.close(fd)) uncertain_ = true; } catch (...) { uncertain_ = true; }
}

bool MonitorRecordingFile::Pin(int fd, const std::string& path,
                               bool directory, bool private_directory) {
  if (fd < 0) return false;
  struct stat identity{};
  if (::fstat(fd, &identity) || identity.st_uid != ::geteuid() ||
      (directory ? !S_ISDIR(identity.st_mode) : !Regular(identity)) ||
      (private_directory && (identity.st_mode & 07777) != 0700)) {
    CloseOnce(fd);
    return false;
  }
  try { pins_.push_back({fd, path, identity, directory, private_directory}); }
  catch (...) { CloseOnce(fd); throw; }
  return true;
}

bool MonitorRecordingFile::PinOwnership() {
  ownership_path_ = support_ + "/.NoNetChatRecordings_" + account_ + ".lock";
  ownership_fd_ = calls_.duplicate(borrowed_ownership_);
  if (ownership_fd_ < 0 || ::fstat(ownership_fd_, &ownership_identity_) ||
      !OwnershipIntact()) return false;
  // A duplicate of the original flock owner succeeds. An independently opened
  // competing owner cannot steal its lock, even in the same process.
  return ::flock(ownership_fd_, LOCK_EX | LOCK_NB) == 0;
}
bool MonitorRecordingFile::OwnershipIntact() const {
  struct stat path{}, held{};
  return ownership_fd_ >= 0 && ::lstat(ownership_path_.c_str(), &path) == 0 &&
      ::fstat(ownership_fd_, &held) == 0 && Same(path, ownership_identity_) &&
      Same(held, ownership_identity_) && Regular(path) && Regular(held) &&
      (path.st_mode & 07777) == 0600 && (held.st_mode & 07777) == 0600 &&
      path.st_size == 0 && held.st_size == 0 &&
      (::fcntl(ownership_fd_, F_GETFD) & FD_CLOEXEC) != 0;
}

bool MonitorRecordingFile::Prepare(const std::string& path) noexcept {
  std::lock_guard<std::mutex> guard(mutex_);
  if (attempted_ || sealed_) return false;
  attempted_ = true;
  try {
    const bool video = container_ == MonitorRecordingContainer::audio_video_matroska;
    const bool memo = container_ == MonitorRecordingContainer::voice_memo_m4a;
    const auto filename = video ? "video.mkv" : "audio.m4a";
    if (!LocalRoot(support_) || !Valid(account_, 64, "0123456789abcdef") ||
        !Valid(id_, 24, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-") ||
        !Valid(binding_, 64, "0123456789abcdef") || !budget_ || budget_ > max_bytes ||
        (container_ != MonitorRecordingContainer::audio_m4a && !video && !memo) ||
        path != support_ + "/NoNetChatRecordings/" + account_ + "/" + id_ + "/" + filename) return Fail();
    pins_.reserve(6);
    if (!Pin(::open(support_.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC),
             support_, true, false) || !PinOwnership()) return Fail();
    std::string current = support_;
    for (const auto& component : {std::string("NoNetChatRecordings"), account_, id_}) {
      current += "/" + component;
      if (!Pin(::openat(pins_.back().fd, component.c_str(),
                       O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC),
               current, true, true)) return Fail();
    }
    const int directory = pins_.back().fd;
    // A substituted FIFO/device must not block before fstat can refuse it.
    // O_NONBLOCK has no effect on the ordinary regular files admitted below.
    if (!Unchanged() || !Pin(::openat(directory, ".owner", O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC),
                             current + "/.owner", false, false)) return Fail();
    marker_fd_ = pins_.back().fd;
    marker_ = std::string("{\"version\":") +
        (memo ? "3" : video ? "2" : "1") +
        ",\"account\":\"" + account_ + "\",\"id\":\"" + id_ +
        (memo ? "\",\"purpose\":\"voiceMemo" : video ?
          "\",\"kind\":\"audioVideo\",\"container\":\"matroska" : "") +
        "\",\"binding\":\"" + binding_ + "\"}";
    if (!MarkerIntact() || !Unchanged()) return Fail();
    const int flags = input_ ? O_RDONLY : O_RDWR | O_CREAT | O_EXCL;
    if (!Pin(::openat(directory, filename, flags | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC, 0600),
             path, false, false)) return Fail();
    fd_ = pins_.back().fd;
    if (!input_ && ::fchmod(fd_, 0600)) return Fail();
    if (input_) {
      const auto size = pins_.back().identity.st_size;
      if (size <= 0 || static_cast<std::uint64_t>(size) > budget_) return Fail();
      bytes_ = static_cast<std::uint64_t>(size);
    }
    if (!Unchanged() || !MarkerIntact()) return Fail();
    prepared_ = true;
    return true;
  } catch (...) { return Fail(); }
}

bool MonitorRecordingFile::WriteAt(std::uint64_t offset, const void* data, std::size_t count) noexcept {
  std::lock_guard<std::mutex> guard(mutex_);
  try {
    if (input_ || sealed_ || failed_ || !prepared_ || !data || !count ||
        offset > bytes_ || offset > budget_ || count > budget_ - offset ||
        !Unchanged() || !MarkerIntact()) return Fail();
    std::size_t written = 0;
    while (written < count) {
      const auto size = calls_.write(fd_, static_cast<const std::uint8_t*>(data) + written,
                                    count - written, static_cast<off_t>(offset + written));
      if (size < 0 && errno == EINTR) continue;
      if (size <= 0 || static_cast<std::size_t>(size) > count - written) return Fail();
      written += static_cast<std::size_t>(size);
      bytes_ = std::max(bytes_, offset + written);
    }
    return Unchanged() && MarkerIntact() ? true : Fail();
  } catch (...) { return Fail(); }
}

ssize_t MonitorRecordingFile::ReadAt(std::uint64_t offset, void* data, std::size_t count) noexcept {
  std::lock_guard<std::mutex> guard(mutex_);
  try {
    if (!input_ || sealed_ || failed_ || !prepared_ || !data || offset > bytes_ ||
        !Unchanged() || !MarkerIntact()) { Fail(); return -1; }
    count = static_cast<std::size_t>(std::min<std::uint64_t>(count, bytes_ - offset));
    std::size_t read = 0;
    while (read < count) {
      const auto size = calls_.read(fd_, static_cast<std::uint8_t*>(data) + read,
                                   count - read, static_cast<off_t>(offset + read));
      if (size < 0 && errno == EINTR) continue;
      if (size <= 0 || static_cast<std::size_t>(size) > count - read) { Fail(); return -1; }
      read += static_cast<std::size_t>(size);
    }
    if (!Unchanged() || !MarkerIntact()) { Fail(); return -1; }
    return static_cast<ssize_t>(read);
  } catch (...) { Fail(); return -1; }
}

MonitorRecordingFile::Closed MonitorRecordingFile::Finish(bool finalized) noexcept {
  std::lock_guard<std::mutex> guard(mutex_);
  if (sealed_) return result_;
  sealed_ = true;
  try {
    if (!finalized || !prepared_ || !bytes_ || !Unchanged() || !MarkerIntact()) Fail();
    if (!input_ && fd_ >= 0 && calls_.sync(fd_)) Fail();
    if (!Unchanged() || !MarkerIntact()) Fail();
  } catch (...) { Fail(); }
  fd_ = marker_fd_ = -1;
  for (auto it = pins_.rbegin(); it != pins_.rend(); ++it) CloseOnce(it->fd);
  pins_.clear();
  // Uncertain IO closure keeps the duplicated flock until process exit. No
  // destructor retry, guessed liveness timeout, borrowed-fd close or LOCK_UN.
  if (!uncertain_ && ownership_fd_ >= 0) {
    const auto owned = ownership_fd_;
    ownership_fd_ = -1;
    CloseOnce(owned);
  }
  result_ = {!uncertain_, !uncertain_ && !failed_, bytes_};
  return result_;
}

bool MonitorRecordingFile::Unchanged() const {
  if (!OwnershipIntact()) return false;
  for (const auto& pin : pins_) {
    struct stat path{}, held{};
    if (::lstat(pin.path.c_str(), &path) || ::fstat(pin.fd, &held) ||
        !Same(path, pin.identity) || !Same(held, pin.identity) ||
        (pin.directory ? !S_ISDIR(path.st_mode) || !S_ISDIR(held.st_mode)
                       : !Regular(path) || !Regular(held)) ||
        (pin.private_directory && (path.st_mode & 07777) != 0700)) return false;
    if (pin.fd == fd_) {
      if ((path.st_mode & 07777) != 0600 || path.st_size < 0 ||
          static_cast<std::uint64_t>(path.st_size) != bytes_ || path.st_size != held.st_size) return false;
      if (input_ && (path.st_size != pin.identity.st_size ||
          path.st_mtim.tv_sec != pin.identity.st_mtim.tv_sec ||
          path.st_mtim.tv_nsec != pin.identity.st_mtim.tv_nsec ||
          path.st_ctim.tv_sec != pin.identity.st_ctim.tv_sec ||
          path.st_ctim.tv_nsec != pin.identity.st_ctim.tv_nsec)) return false;
    }
  }
  return true;
}
std::string MonitorRecordingFile::ReadMarker(std::size_t size) const {
  struct stat info{};
  if (marker_fd_ < 0 || ::fstat(marker_fd_, &info) || info.st_size != static_cast<off_t>(size)) return {};
  std::string result(size, '\0');
  std::size_t read = 0;
  while (read < size) {
    const auto count = ::pread(marker_fd_, result.data() + read, size - read, static_cast<off_t>(read));
    if (count < 0 && errno == EINTR) continue;
    if (count <= 0 || static_cast<std::size_t>(count) > size - read) return {};
    read += static_cast<std::size_t>(count);
  }
  if (::fstat(marker_fd_, &info) || info.st_size != static_cast<off_t>(size)) return {};
  return result;
}
bool MonitorRecordingFile::MarkerIntact() const {
  return !marker_.empty() && ReadMarker(marker_.size()) == marker_;
}

}  // namespace nonet
