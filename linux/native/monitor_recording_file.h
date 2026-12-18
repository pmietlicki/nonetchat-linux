#ifndef NONET_LINUX_MONITOR_RECORDING_FILE_H_
#define NONET_LINUX_MONITOR_RECORDING_FILE_H_

#include <sys/stat.h>
#include <sys/types.h>

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace nonet {

// Local codec IPC tags. Existing audio and video keep their assigned values.
enum class MonitorRecordingContainer { audio_m4a = 0, audio_video_matroska = 1, voice_memo_m4a = 2 };

// Linux counterpart of the Apple/Windows owned output. The caller supplies a
// native-resolved support root and a locally admitted binding, never a peer URL.
// A private helper inherits the account's flock descriptor; this class duplicates
// it and never unlocks/closes the borrowed descriptor. The outer storage owner
// must not LOCK_UN until every helper and file has positively drained.
class MonitorRecordingFile final {
 public:
  // FileTransferLayout.maxNativeBytes; account-wide admission is also required
  // in the recorder. This per-file guard alone grants no storage budget.
  static constexpr std::uint64_t max_bytes = 2000000000ULL;
  struct Closed {
    bool released = false;
    bool valid = false;
    std::uint64_t bytes = 0;
  };
  struct Calls {
    std::function<ssize_t(int, const void*, std::size_t, off_t)> write;
    std::function<ssize_t(int, void*, std::size_t, off_t)> read;
    std::function<int(int)> sync, close, duplicate;
    Calls();
  };

  MonitorRecordingFile(std::string trusted_support, std::string account_hash,
                       std::string id, std::string binding,
                       MonitorRecordingContainer container, bool input,
                       std::uint64_t byte_budget, int borrowed_ownership,
                       Calls calls = Calls());
  ~MonitorRecordingFile();
  MonitorRecordingFile(const MonitorRecordingFile&) = delete;
  MonitorRecordingFile& operator=(const MonitorRecordingFile&) = delete;

  bool Prepare(const std::string& requested_path) noexcept;
  bool WriteAt(std::uint64_t offset, const void* data, std::size_t count) noexcept;
  // Pinned read-only descriptor plus size/timestamp/path guards. These guards
  // are not a content snapshot: the codec inspector still needs the journal's
  // expected SHA and positive decoder/file closure before publishing metadata.
  ssize_t ReadAt(std::uint64_t offset, void* data, std::size_t count) noexcept;
  // Serializes behind all admitted IO. A failed close is terminal: its integer
  // may already belong to another file. Retain the graph barrier, never retry it.
  Closed Finish(bool container_finalized) noexcept;

 private:
  struct PinState {
    int fd;
    std::string path;
    struct stat identity;
    bool directory, private_directory;
  };
  bool Fail() noexcept;
  bool Pin(int fd, const std::string& path, bool directory, bool private_directory);
  bool PinOwnership();
  bool OwnershipIntact() const;
  bool Unchanged() const;
  std::string ReadMarker(std::size_t size) const;
  bool MarkerIntact() const;
  void CloseOnce(int fd) noexcept;

  std::mutex mutex_;
  const std::string support_, account_, id_, binding_;
  const MonitorRecordingContainer container_;
  const bool input_;
  const std::uint64_t budget_;
  const int borrowed_ownership_;
  Calls calls_;
  std::vector<PinState> pins_;
  std::string marker_, ownership_path_;
  struct stat ownership_identity_{};
  int fd_ = -1, marker_fd_ = -1, ownership_fd_ = -1;
  bool attempted_ = false, prepared_ = false, sealed_ = false;
  bool failed_ = false, uncertain_ = false;
  std::uint64_t bytes_ = 0;
  Closed result_;
};

}  // namespace nonet
#endif
