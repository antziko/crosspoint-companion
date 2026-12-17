#pragma once

#include <Print.h>
#include <common/FsApiConstants.h>  // for oflag_t
#include <freertos/semphr.h>

#include <memory>
#include <string>
#include <vector>

class HalFile;

enum class UsbDriveState : uint8_t {
  Unsupported,
  WaitingForHost,
  Connected,
  Ejected,
  Disconnected,
  IoError,
};

class HalStorage {
 public:
  HalStorage();
  bool begin();
  // Mount the card again after it stopped answering mid-session. Open HalFile
  // handles are invalid afterwards.
  bool remount();
  bool ready() const;
  // USB Drive hands the raw block device to the host and exclusively owns the SD card
  // while active: the filesystem is detached, so every other storage user must have
  // stopped before beginUsbDrive() and the device must reboot after endUsbDrive().
  bool beginUsbDrive();
  bool disconnectUsbDriveHost();
  void endUsbDrive();
  UsbDriveState usbDriveState() const;
  // Stop the SD card for deep sleep: unmount, stop the SDMMC host, and release
  // the bus pads (no-op on SPI boards). Call only after all file users have
  // stopped; open HalFiles become invalid. A deep-sleep wake resets the MCU and
  // mounts storage again through begin().
  void prepareForDeepSleep();
  // Card capacity and used space (the first used-space call scans the FAT; the SDK caches it ~20 s).
  uint64_t sdTotalBytes();
  // False means unavailable, including a failed scan; zero can also be a valid result.
  bool sdUsedBytes(uint64_t& usedBytes);
  std::vector<String> listFiles(const char* path = "/", int maxFiles = 200);
  // Read the entire file at `path` into a String. Returns empty string on failure.
  String readFile(const char* path);
  // Low-memory helpers:
  // Stream the file contents to a `Print` (e.g. `Serial`, or any `Print`-derived object).
  // Returns true on success, false on failure.
  bool readFileToStream(const char* path, Print& out, size_t chunkSize = 256);
  // Read up to `bufferSize-1` bytes into `buffer`, null-terminating it. Returns bytes read.
  size_t readFileToBuffer(const char* path, char* buffer, size_t bufferSize, size_t maxBytes = 0);
  // Read the whole file at `path` into `out`. Fails (without allocating) on
  // missing, directory, empty, above-`cap`, or short-read files.
  bool readFileToString(const char* moduleName, const std::string& path, size_t cap, std::string& out);
  // Write a string to `path` on the SD card. Overwrites existing file.
  // Returns true on success.
  bool writeFile(const char* path, const String& content);
  // Ensure a directory exists, creating it if necessary. Returns true on success.
  bool ensureDirectoryExists(const char* path);

  HalFile open(const char* path, const oflag_t oflag = O_RDONLY);
  bool mkdir(const char* path, const bool pFlag = true);
  bool exists(const char* path);
  bool remove(const char* path);
  bool rename(const char* oldPath, const char* newPath);
  // Paths inside a .matcha volume ("vol.matcha/page_0001.jpg", see MatchaContainer.h) work only
  // with exists() and openFileForRead(); every other call sees the real SD card.
  // Move a fully written temp file over `path`, replacing any existing file.
  bool replaceFile(const char* tmpPath, const char* path);
  bool rmdir(const char* path);

  bool openFileForRead(const char* moduleName, const char* path, HalFile& file);
  bool openFileForRead(const char* moduleName, const std::string& path, HalFile& file);
  bool openFileForRead(const char* moduleName, const String& path, HalFile& file);
  bool openFileForWrite(const char* moduleName, const char* path, HalFile& file);
  bool openFileForWrite(const char* moduleName, const std::string& path, HalFile& file);
  bool openFileForWrite(const char* moduleName, const String& path, HalFile& file);
  // Open for append (creates if missing, does not truncate). Used by the SD debug log.
  bool openFileForAppend(const char* moduleName, const char* path, HalFile& file);
  bool removeDir(const char* path);

  static HalStorage& getInstance() { return instance; }

  // SD write tripwire (diagnostic). After write operations (throttled to once a second) the
  // first 64 root-directory entries are read back through SdFat -- i.e. from its sector cache,
  // where the X4 root overwrites started -- and validated as FAT entries. When several are
  // invalid, a report (first bad entry + the recent write operations) goes to
  // /.crosspoint/sd_guard.txt and every later write is refused until restart, so nothing more
  // is damaged. exFAT cards are skipped.
  bool guardTripped() const { return guardTripped_; }
  // Records a write-type operation for the report and runs the throttled check. Called by the
  // HAL's own write paths; must run under StorageLock.
  void guardNoteWrite(const char* op, const char* path);

  class StorageLock;  // private class, used internally

 private:
  static HalStorage instance;

  bool initialized = false;
  SemaphoreHandle_t storageMutex = nullptr;
  volatile bool guardTripped_ = false;
  bool guardDisabled_ = false;  // exFAT card
  bool guardWarned_ = false;    // a below-threshold bad entry was logged once
  unsigned long guardLastCheckMs_ = 0;
  void guardCheckRoot(const char* trigger);
  bool guardIsExFat();
  void guardWriteReport(const char* trigger, int firstBadIndex, int badCount, const uint8_t* entry);
  bool guardRefuse(const char* op, const char* path) const;
};

#define Storage HalStorage::getInstance()

class HalFile : public Print {
  friend class HalStorage;
  class Impl;
  std::unique_ptr<Impl> impl;
  explicit HalFile(std::unique_ptr<Impl> impl);

 public:
  HalFile();
  ~HalFile();
  HalFile(HalFile&&);
  HalFile& operator=(HalFile&&);
  HalFile(const HalFile&) = delete;
  HalFile& operator=(const HalFile&) = delete;

  void flush();
  size_t getName(char* name, size_t len);
  size_t size();
  size_t fileSize();
  uint64_t fileSize64();
  bool seek(size_t pos);
  bool seek64(uint64_t pos);
  bool seekCur(int64_t offset);
  bool seekSet(size_t offset);
  bool truncate(uint64_t length);
  int available() const;
  size_t position() const;
  int read(void* buf, size_t count);
  int read();  // read a single byte
  // Print's block-write virtual. Without this override Print::write(buf, count)
  // falls back to its default loop of one write(uint8_t) per byte -- and every one
  // of those takes the storage mutex. Anything writing through a Print& (stream
  // serialisers, item extraction) paid that per byte.
  size_t write(const uint8_t* buf, size_t count) override;
  size_t write(const void* buf, size_t count);
  size_t write(uint8_t b) override;
  bool rename(const char* newPath);
  bool isDirectory() const;
  void rewindDirectory();
  bool close();
  HalFile openNextFile();
  bool isOpen() const;
  operator bool() const;

 private:
  // Narrows a read-only file to [offset, offset + length): an entry inside a .matcha container
  // (see MatchaContainer.h). Positions, sizes and reads are then relative to the entry.
  bool setWindow(uint32_t offset, uint32_t length);
};

// Downstream code must use Storage instead of SdMan
#ifdef SdMan
#undef SdMan
#endif
