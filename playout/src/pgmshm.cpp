#include "pgmshm.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cstring>
#include <ctime>

#include "common.h"

namespace tmp {

namespace {
constexpr size_t HDR = 64, SLOT_HDR = 32;
struct Hdr {
  char magic[8];
  uint32_t w, h, slots, slot_bytes, channels, max_samples;
  std::atomic<uint64_t> wseq;
  uint64_t boot;
  uint64_t pad[2];
};
static_assert(sizeof(Hdr) == HDR, "header layout");
static_assert(sizeof(std::atomic<uint64_t>) == 8, "atomic layout");
}  // namespace

PgmShm::~PgmShm() {
  if (base_) munmap(base_, size_);
}

bool PgmShm::open(const std::string& path) {
  slot_bytes_ = SLOT_HDR + size_t(PV_W) * PV_H * 2 + size_t(PV_MAXS) * CH * 4;
  slot_bytes_ = (slot_bytes_ + 63) & ~size_t(63);
  size_ = HDR + slot_bytes_ * PV_SLOTS;
  int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
  if (fd < 0) { logf("pgm preview: cannot open %s", path.c_str()); return false; }
  if (ftruncate(fd, off_t(size_)) != 0) { ::close(fd); logf("pgm preview: cannot size %s", path.c_str()); return false; }
  void* p = mmap(nullptr, size_, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  ::close(fd);
  if (p == MAP_FAILED) { logf("pgm preview: mmap failed"); return false; }
  base_ = static_cast<uint8_t*>(p);
  auto* h = reinterpret_cast<Hdr*>(base_);
  h->wseq.store(0);
  memset(h->magic, 0, 8);   // reader: not valid while the header is rewritten
  h->w = PV_W; h->h = PV_H; h->slots = PV_SLOTS; h->slot_bytes = uint32_t(slot_bytes_);
  h->channels = CH; h->max_samples = PV_MAXS;
  timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  h->boot = uint64_t(ts.tv_sec) * 1000000000ull + uint64_t(ts.tv_nsec);
  for (int k = 0; k < PV_SLOTS; k++)
    reinterpret_cast<std::atomic<uint64_t>*>(base_ + HDR + slot_bytes_ * k)->store(0);
  std::atomic_thread_fence(std::memory_order_release);
  memcpy(h->magic, "TMPGM1\0\0", 8);
  logf("pgm preview: %s (%dx%d, %d slots)", path.c_str(), PV_W, PV_H, PV_SLOTS);
  return true;
}

void PgmShm::write(const uint8_t* f, const int32_t* audio, int samples, int64_t out, int64_t src, uint32_t flags) {
  if (!base_) return;
  uint64_t seq = ++seq_;
  uint8_t* s = base_ + HDR + slot_bytes_ * (seq % PV_SLOTS);
  auto* sseq = reinterpret_cast<std::atomic<uint64_t>*>(s);
  sseq->store(0, std::memory_order_relaxed);
  std::atomic_thread_fence(std::memory_order_release);
  memcpy(s + 8, &out, 8);
  memcpy(s + 16, &src, 8);
  memcpy(s + 24, &flags, 4);
  uint32_t ns = uint32_t(samples < 0 ? 0 : samples > PV_MAXS ? PV_MAXS : samples);
  memcpy(s + 28, &ns, 4);
  uint8_t* v = s + SLOT_HDR;
  if (!f) {
    for (size_t i = 0; i < size_t(PV_W) * PV_H * 2; i += 4) { v[i] = 0x80; v[i + 1] = 0x10; v[i + 2] = 0x80; v[i + 3] = 0x10; }
  } else {
    // top field only (even lines = 540, no vertical scaling), 1920 -> 960 by averaging pixel pairs:
    // out pair m (U Y0 V Y1) <- source pairs 2m, 2m+1: U, V = chroma average, Y0/Y1 = luma pair averages
    static_assert(PV_W * 2 == W && PV_H * 2 == H, "preview = top field at half width");
    for (int y = 0; y < PV_H; y++) {
      const uint8_t* sr = f + size_t(2 * y) * ROW;
      uint8_t* dr = v + size_t(y) * PV_W * 2;
      for (int m = 0; m < PV_W / 2; m++, sr += 8, dr += 4) {
        dr[0] = uint8_t((sr[0] + sr[4] + 1) >> 1);   // U
        dr[1] = uint8_t((sr[1] + sr[3] + 1) >> 1);   // Y
        dr[2] = uint8_t((sr[2] + sr[6] + 1) >> 1);   // V
        dr[3] = uint8_t((sr[5] + sr[7] + 1) >> 1);   // Y
      }
    }
  }
  int32_t* a = reinterpret_cast<int32_t*>(v + size_t(PV_W) * PV_H * 2);
  if (audio) memcpy(a, audio, size_t(ns) * CH * 4);
  else memset(a, 0, size_t(ns) * CH * 4);
  std::atomic_thread_fence(std::memory_order_release);
  sseq->store(seq, std::memory_order_release);
  reinterpret_cast<Hdr*>(base_)->wseq.store(seq, std::memory_order_release);
}

}  // namespace tmp
