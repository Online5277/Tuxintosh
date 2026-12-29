// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <sys/mman.h>
#include <cstdint>
#include <cstring>
#include <vector>
#if defined(__AVX512F__) && defined(__AVX512BW__)
#include <immintrin.h>
#endif

#include "hostlink.h"

namespace idroid::hostlink {

// Apfelkern: one connection's last BGRX picture. A scan retains exactly the bytes
// it sends. The guest may draw again while the client is reading the previous update.
class PanelDamage {
 public:
  uint32_t x = 0, y = 0, width = 0, height = 0;

  PanelDamage() = default;
  PanelDamage(const PanelDamage&) = delete;
  PanelDamage& operator=(const PanelDamage&) = delete;
  ~PanelDamage() { releaseImage(); }

  void reset() { screen_width_ = screen_height_ = 0; }
  uint32_t screenWidth() const { return screen_width_; }
  uint32_t screenHeight() const { return screen_height_; }

  // Seed the snapshot from an already-copied tight BGRX buffer (width * height * 4)
  // after a direct-to-SHM fast-path burst so the next capture() can accurately
  // detect when a fullscreen 3D workload returns to partial or idle updates.
  bool seedSnapshot(uint32_t w, uint32_t h, const uint8_t* tight_bgrx) {
    const size_t total = size_t{w} * h * 4;
    if (!tight_bgrx || !w || !h || !allocImage(total)) return false;
    screen_width_ = w;
    screen_height_ = h;
    row_.resize(size_t{w} * 4);
    memcpy(image_ptr_, tight_bgrx, total);
    return true;
  }

  // The scanout is held only during capture. Skip unchanged rows, including their
  // padding, and widen the rectangle only for differences outside the bounds so far.
  bool capture(const Picture& p) {
    const size_t stride = size_t{p.width} * 4;
    if (!p.pixels || !p.width || !p.height || p.rgba16f || p.bytes_per_row < stride) return false;
    if (p.width != screen_width_ || p.height != screen_height_) {
      x = y = 0;
      width = screen_width_ = p.width;
      height = screen_height_ = p.height;
      const size_t total = stride * height;
      if (!allocImage(total)) return false;
      row_.resize(stride);
      if (p.bytes_per_row == stride) {
        memcpy(image_ptr_, p.pixels, total);
      } else {
        for (uint32_t i = 0; i < height; ++i)
          memcpy(image_ptr_ + i * stride, p.pixels + i * p.bytes_per_row, stride);
      }
      return true;
    }

    x = p.width;
    y = p.height;
    uint32_t right = 0, bottom = 0;
#if defined(__AVX512F__) && defined(__AVX512BW__)
    // Single-pass Zen 4 AVX-512 diff + snapshot update: loads each 64-byte chunk
    // once into a ZMM register, skips unchanged chunks with zero writes, and
    // updates `image_ptr_` directly from the same register so no scratch row copy is needed.
    for (uint32_t i = 0; i < p.height; ++i) {
      const uint8_t* src = p.pixels + i * p.bytes_per_row;
      uint8_t* last = image_ptr_ + i * stride;
      bool dirty = false;
      uint32_t px = 0;
      for (; px + 16 <= p.width; px += 16) {
        const size_t off = size_t{px} * 4;
        const __m512i sv = _mm512_loadu_si512(reinterpret_cast<const void*>(src + off));
        const __m512i lv = _mm512_loadu_si512(reinterpret_cast<const void*>(last + off));
        const __mmask16 neq = _mm512_cmpneq_epi32_mask(sv, lv);
        if (neq) {
          _mm512_storeu_si512(reinterpret_cast<void*>(last + off), sv);
          const uint32_t first = px + static_cast<uint32_t>(__builtin_ctz(neq));
          const uint32_t end = px + 32u - static_cast<uint32_t>(__builtin_clz(static_cast<uint32_t>(neq)));
          if (first < x) x = first;
          if (end > right) right = end;
          dirty = true;
        }
      }
      for (; px < p.width; ++px) {
        uint32_t s, l;
        memcpy(&s, src + size_t{px} * 4, 4);
        memcpy(&l, last + size_t{px} * 4, 4);
        if (s != l) {
          memcpy(last + size_t{px} * 4, &s, 4);
          if (px < x) x = px;
          if (px + 1 > right) right = px + 1;
          dirty = true;
        }
      }
      if (dirty) {
        if (y == p.height) y = i;
        bottom = i + 1;
      }
    }
#else
    for (uint32_t i = 0; i < p.height; ++i) {
      const uint8_t* src = p.pixels + i * p.bytes_per_row;
      uint8_t* last = image_ptr_ + i * stride;
      if (!memcmp(src, last, stride)) continue;
      if (x || right < p.width) {
        // The Intel scanout has no producer fence. Calculate bounds and update
        // the snapshot from the same copy, even if the guest repaints this row.
        memcpy(row_.data(), src, stride);
        src = row_.data();
        uint32_t a = 0, b = p.width;
        while (a + 16 <= x && !memcmp(src + a * 4, last + a * 4, 64)) a += 16;
        while (a < x && !memcmp(src + a * 4, last + a * 4, 4)) ++a;
        while (b >= right + 16 && !memcmp(src + b * 4 - 64, last + b * 4 - 64, 64)) b -= 16;
        while (b > right && !memcmp(src + b * 4 - 4, last + b * 4 - 4, 4)) --b;
        if (a >= b) continue;  // changed back between memcmp and the copy
        x = a;
        right = b;
      }
      if (y == p.height) y = i;
      bottom = i + 1;
      // The matching prefix and suffix already have the right bytes.
      memcpy(last + size_t{x} * 4, src + size_t{x} * 4, size_t{right - x} * 4);
    }
#endif
    if (!bottom) return false;
    width = right - x;
    height = bottom - y;
    return true;
  }

  struct Rows {
    const uint8_t* pixels;
    size_t stride;
  };

  // Send large rectangles straight from the snapshot. For narrow strips a
  // small copy costs less than importing hundreds of tiny iovecs in the kernel.
  Rows rows(std::vector<uint8_t>& scratch) const {
    const size_t stride = size_t{screen_width_} * 4;
    const uint8_t* start = image_ptr_ + y * stride + size_t{x} * 4;
    const size_t row = size_t{width} * 4;
    if (row == stride || row > 1024 || height < 8) return {start, stride};
    scratch.resize(row * height);
    for (uint32_t i = 0; i < height; ++i)
      memcpy(scratch.data() + i * row, start + i * stride, row);
    return {scratch.data(), row};
  }

  // Copy the dirty rectangle tightly packed into a destination buffer (e.g. SHM slot).
  // Keep normal cached memcpy so the 9.2 MiB scanout stays hot in L3 cache for
  // immediate consumption by apfelkern's OpenGL upload.
  void copyTo(uint8_t* dst) const {
    const size_t stride = size_t{screen_width_} * 4;
    const uint8_t* start = image_ptr_ + y * stride + size_t{x} * 4;
    const size_t row = size_t{width} * 4;
    if (row == stride) {
      memcpy(dst, start, row * height);
    } else {
      for (uint32_t i = 0; i < height; ++i)
        memcpy(dst + size_t{i} * row, start + size_t{i} * stride, row);
    }
  }

 private:
  void releaseImage() {
    if (mmap_base_) {
      munmap(mmap_base_, mmap_bytes_);
      mmap_base_ = nullptr;
      mmap_bytes_ = 0;
    }
    image_ptr_ = nullptr;
  }

  bool allocImage(size_t bytes) {
    if (mmap_base_ && mmap_bytes_ >= bytes) {
      image_ptr_ = mmap_base_;
      return true;
    }
    releaseImage();
    // Back the 9+ MiB snapshot with 2 MiB transparent hugepages to avoid thousands
    // of 4 KiB TLB misses during every 165 Hz AVX-512 full-frame damage scan.
    const size_t aligned = (bytes + 4095u) & ~size_t{4095u};
    void* mem = mmap(nullptr, aligned, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem != MAP_FAILED) {
#ifdef MADV_HUGEPAGE
      madvise(mem, aligned, MADV_HUGEPAGE);
#endif
      mmap_base_ = static_cast<uint8_t*>(mem);
      mmap_bytes_ = aligned;
      image_ptr_ = mmap_base_;
      image_fallback_.clear();
      return true;
    }
    image_fallback_.resize(bytes);
    image_ptr_ = image_fallback_.data();
    return image_ptr_ != nullptr;
  }

  uint32_t screen_width_ = 0, screen_height_ = 0;
  uint8_t* mmap_base_ = nullptr;
  size_t mmap_bytes_ = 0;
  uint8_t* image_ptr_ = nullptr;
  std::vector<uint8_t> image_fallback_, row_;
};

}  // namespace idroid::hostlink
