// The kernel counts the blocks that it reads for a thread, those that
// madvise() asks for included. So the count keeps DiskReads active after the
// waiting has stopped.

#include "aster/core/disk_reads.h"

#if defined(__linux__) && !defined(ASTER_BAREMETAL)
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>
#endif

namespace aster {

#if defined(__linux__) && !defined(ASTER_BAREMETAL)

namespace {

void Advise(const void* data, size_t bytes, int advice) {
  if (bytes == 0) return;
  static const uintptr_t page = static_cast<uintptr_t>(::sysconf(_SC_PAGESIZE));
  const auto begin = reinterpret_cast<uintptr_t>(data) & ~(page - 1);
  const uintptr_t end = reinterpret_cast<uintptr_t>(data) + bytes;
  (void)::madvise(reinterpret_cast<void*>(begin), end - begin, advice);
}

}  // namespace

void ReadPages(const void* data, size_t bytes) {
  Advise(data, bytes, MADV_WILLNEED);
}

void DropPages(const void* data, size_t bytes) {
#if defined(MADV_PAGEOUT)
  Advise(data, bytes, MADV_PAGEOUT);  // a hint: older kernels refuse it
#else
  (void)data;
  (void)bytes;
#endif
}

RepeatedReads::RepeatedReads(const void* data, size_t bytes)
    : data_(data), bytes_(bytes) {
  Advise(data_, bytes_, MADV_NORMAL);
}
RepeatedReads::~RepeatedReads() { Advise(data_, bytes_, MADV_RANDOM); }

void DiskReads::Update(uint64_t many) {
#if defined(RUSAGE_THREAD)
  rusage usage;
  if (::getrusage(RUSAGE_THREAD, &usage) != 0) return;
  constexpr uint64_t kBlocksPerPage = 8;  // of 512 bytes
  const uint64_t pages =
      static_cast<uint64_t>(usage.ru_inblock) / kBlocksPerPage;
  const uint64_t read = pages - seen_;
  seen_ = pages;
  active_ = read >= (active_ ? many / 2 : many);
#else
  (void)many;
#endif
}

#else

void ReadPages(const void*, size_t) {}
void DropPages(const void*, size_t) {}
RepeatedReads::RepeatedReads(const void* data, size_t bytes)
    : data_(data), bytes_(bytes) {}
RepeatedReads::~RepeatedReads() = default;
void DiskReads::Update(uint64_t) {}

#endif

}  // namespace aster
