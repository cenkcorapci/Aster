#pragma once

// Reading ahead in mapped files that do not fit into memory.
//
// A mapped page that is not in memory is read when it is touched, and the
// thread waits: one page at a time, although an SSD serves dozens at once.
// Code that knows what it touches next can ask for all of it before. The
// system call costs time too, so this is only worth it while data really comes
// from the disk, which DiskReads tells. Linux only; elsewhere nothing happens.

#include <cstddef>
#include <cstdint>

namespace aster {

// Asks for the pages of [data, data + bytes) and does not wait for them. Any
// address is fine; other memory than that of mapped files is left alone.
void ReadPages(const void* data, size_t bytes);

// Gives the memory that holds these pages back, which are read again when they
// are touched. For a mapped file that has been read through and is not needed
// soon: else its pages stay while others that are needed are given up.
void DropPages(const void* data, size_t bytes);

// For work that keeps coming back to all of a mapped range which is advised to
// be read at random. With that advice Linux does not notice which pages are in
// use and gives them up as readily as others; without it, a miss may read more
// than the page. Takes the advice back, and gives it again at the end.
class RepeatedReads {
 public:
  RepeatedReads(const void* data, size_t bytes);
  ~RepeatedReads();
  RepeatedReads(const RepeatedReads&) = delete;
  RepeatedReads& operator=(const RepeatedReads&) = delete;

 private:
#if defined(__linux__) && !defined(ASTER_BAREMETAL)
  const void* data_;
  size_t bytes_;
#endif
};

// Whether the calling thread has been waiting for the disk.
class DiskReads {
 public:
  static DiskReads& OfThread() {
    thread_local DiskReads reads;
    return reads;
  }

  bool active() const { return active_; }

  // To be called every now and then, after a stretch of work: `many` pages read
  // from the disk since the last call make it worth to read ahead, and it stays
  // so until they are fewer than half of that.
  void Update(uint64_t many);

  // Counts a step of a graph search, about 10 vectors. Looks at the reads every
  // 32 steps, across searches: the look costs as much as scoring a few vectors.
  void Step() {
    if (++steps_ % 32 == 0) Update(8);
  }

 private:
#if defined(__linux__) && !defined(ASTER_BAREMETAL)
  uint64_t seen_ = 0;
#endif
  uint32_t steps_ = 0;
  bool active_ = false;
};

// For a pass over a mapped range in order, whose file is otherwise advised to
// be read at random: asks for the next part before the pass gets there. It
// costs two system calls per MiB, so there is no need to look whether it helps.
class PassAhead {
 public:
  PassAhead(const void* data, size_t bytes)
      : data_(static_cast<const uint8_t*>(data)), bytes_(bytes) {}

  // The pass is at this byte. Calls must not go back.
  void At(size_t offset) {
    while (asked_ < bytes_ && offset + kPart >= asked_) {
      const size_t part = bytes_ - asked_ < kPart ? bytes_ - asked_ : kPart;
      ReadPages(data_ + asked_, part);
      asked_ += part;
    }
  }

 private:
  static constexpr size_t kPart = size_t{512} << 10;
  const uint8_t* data_;
  size_t bytes_;
  size_t asked_ = 0;
};

}  // namespace aster
