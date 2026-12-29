// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Apfelkern: the type 4 IOAccelDisplayPipe client of Intel WindowServer.
// Included in iokit.cpp's private namespace next to the IOSurface scanout.
// The selector numbers, transaction offsets and notification words follow
// Reims' RgfxDisplayPipeUserClient.cpp and RgfxPipe{Notifications,Transactions}.hpp.
// The notification envelope follows the public ABI in OSMessageNotification.h
// and the 64-bit layout used by IOUserClient::sendAsyncResult64.
namespace intel_pipe {

constexpr int32_t kNotAttached = static_cast<int32_t>(0xe00002d9);
constexpr int32_t kNotReady = static_cast<int32_t>(0xe00002d8);
constexpr int32_t kTimeout = static_cast<int32_t>(0xe00002d6);
constexpr int32_t kBusy = static_cast<int32_t>(0xe00002d5);

struct Registration {
  uint32_t port = 0;
  uint64_t refs[8] = {};
  uint64_t callback = 0, refcon = 0;
};

struct Transaction {
  uint32_t id = 0, surface = 0;
  uint64_t cookie = 0;
};

// The two outstanding transactions include the one waiting for GPU writes.
struct Pipe {
  bool active = false;
  unsigned head = 0;
  uint64_t key = 0, generation = 0;
  uint32_t issued = 0, begun = 0, completed = 0, completion_words = 0;
  Registration events;
  Registration vbl[4];
  unsigned waiting = 0;
  Transaction pending[2];
  unsigned count = 0;
  bool presenting = false;
  uint32_t last_surface = 0;
  unsigned logged = 0;
};

std::mutex mutex;
std::condition_variable work, vbl_work, progress;
Pipe pipes[16];
uint64_t generation = 0;
bool running = false;
std::atomic<uint64_t> g_last_vbl_fire_ns{0};
std::atomic<uint64_t> g_vbl_count{0};

Pipe* find(uint64_t key) {
  for (auto& p : pipes)
    if (p.active && p.key == key) return &p;
  return nullptr;
}

void after_fork() {
  // The parent owns all queued references and its host thread.
  new (&mutex) std::mutex();
  new (&work) std::condition_variable();
  new (&vbl_work) std::condition_variable();
  new (&progress) std::condition_variable();
  // Apfelkern: most processes never open a display pipe. Leave their
  // demand-zero pages untouched. Compare the entire record since a child
  // can inherit a partially closed or not-yet-active pipe.
  static constexpr Pipe empty{};
  for (auto& p : pipes)
    if (memcmp(&p, &empty, sizeof p) != 0) p = {};
  running = false;
}

void close(uint64_t key) {
  std::unique_lock<std::mutex> guard(mutex);
  Pipe* p = find(key);
  if (!p) return;
  const Pipe old = *p;
  *p = {};
  progress.notify_all();
  guard.unlock();
  // The worker releases its own temporary hold after the GPU read finishes.
  for (unsigned i = old.presenting ? 1 : 0; i < old.count; ++i)
    if (old.pending[i].surface) iosurface::unhold(old.pending[i].surface);
}

uint32_t word(const std::string& bytes, size_t offset) {
  uint32_t v;
  memcpy(&v, bytes.data() + offset, sizeof v);
  return v;
}
uint64_t wide(const std::string& bytes, size_t offset) {
  uint64_t v;
  memcpy(&v, bytes.data() + offset, sizeof v);
  return v;
}

// The 64-bit notification starts after a 24-byte Mach header. The argument
// array immediately follows the 4-byte IOReturn. Only the enclosing message
// has tail padding. Reference 0 belongs to the kernel and reaches the client as 0.
void notify(const Registration& r, const uint64_t* words, uint32_t count) {
  if (!r.port || count > 11) return;
  const uint32_t disposition = ipc::port_is_receive(r.port) ? 20u : 19u;  // MAKE_SEND or COPY_SEND
  const uint32_t bytes = 104 + count * 8;
  uint32_t message[26 + 2 * 11] = {disposition, bytes, r.port, 0, 0, 53, 4 + count * 8, 150};
  memcpy(message + 10, r.refs + 1, sizeof r.refs - sizeof r.refs[0]);
  memcpy(message + 25, words, count * 8);
  const auto result = ipc::kernel_send(r.port, disposition, reinterpret_cast<const uint8_t*>(message), bytes);
  if (result && !said_before(0x7069706500000000ull | r.port))
    ILOG(kMissing, "Intel pipe: cannot deliver %u words to %#x (%#llx)", count, r.port,
         static_cast<unsigned long long>(result));
}

void complete(Pipe& p, const Transaction& t, uint64_t time) {
  p.completed = t.id;
  // A zero cookie is a synchronous handover to the CPU. WindowServer waits
  // with selector 9 and has no callback context for that transaction.
  if (t.cookie && p.events.port) {
    uint64_t args[11] = {};
    args[0] = t.cookie;
    args[1] = static_cast<uint64_t>(t.id) << 32;
    args[3] = time;
    args[8] = 1;
    notify(p.events, args, p.completion_words);
  }
  progress.notify_all();
}

bool has_waiting() {
  for (const auto& p : pipes)
    if (p.waiting) return true;
  return false;
}

bool has_transactions() {
  for (const auto& p : pipes)
    if (p.count) return true;
  return false;
}

// Dedicated hardware VBlank clock thread: delivers VBL callbacks at exact
// panelRefreshHz() cadence without ever blocking on GPU/PCIe surface readbacks.
void* vbl_refresh(void*) {
  std::unique_lock<std::mutex> guard(mutex);
  hostlink::PanelVBlank vbl;
  uint64_t last_fired_due = 0;
  for (;;) {
    if (vbl.due && !has_waiting()) vbl = {};
    vbl_work.wait(guard, has_waiting);
    uint64_t now = commpage::absolute_time();
    const int hz = hostlink::panelRefreshHz();
    vbl.schedule(now, hz, false, true);
    if (vbl.due <= last_fired_due) {
      vbl = {};
      vbl.schedule(last_fired_due + 1, hz, false, true);
    }
    while (vbl.due > now) {
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::nanoseconds(vbl.due - now);
      vbl_work.wait_until(guard, deadline, [] { return !has_waiting(); });
      if (!has_waiting()) {
        vbl = {};
        break;
      }
      now = commpage::absolute_time();
    }
    if (!has_waiting()) continue;
    const uint64_t fire = now;
    if (fire >= vbl.next) vbl.schedule(fire, hz, false, true);
    const uint64_t due = vbl.due;
    const uint64_t next = vbl.next;
    last_fired_due = due;
    g_last_vbl_fire_ns.store(fire, std::memory_order_relaxed);
    g_vbl_count.fetch_add(1, std::memory_order_relaxed);
    for (unsigned h = 0; h < intel_display::count(); ++h)
      intel_vbl(g_vbl_page[h].load(std::memory_order_relaxed));
    Registration batch[64];
    unsigned nbatch = 0;
    for (auto& p : pipes) {
      for (unsigned i = 0; i < p.waiting && nbatch < 64; ++i)
        batch[nbatch++] = p.vbl[i];
      p.waiting = 0;
    }
    vbl = {};
    guard.unlock();
    for (unsigned i = 0; i < nbatch; ++i) {
      const Registration& r = batch[i];
      const uint64_t args[] = {r.callback, r.refcon, static_cast<uint32_t>(due), due >> 32,
                               static_cast<uint64_t>(next) & 0xffffffffull, next >> 32};
      notify(r, args, 6);
    }
    guard.lock();
  }
}

// Dedicated pipelined scanout worker: downloads and flips committed GPU
// surfaces immediately in parallel with WindowServer encoding the next frame.
// WindowServer is already paced to the exact panelRefreshHz() grid by
// fb_watch (StdFBShmem_t), so flipping immediately avoids ratchet drift and
// delivers complete() with maximum headroom for the next 165 Hz frame.
void* refresh(void*) {
  static const bool early_complete_enabled = [] {
    const char* env = getenv("TUX_PIPE_EARLY_COMPLETE");
    return !env || strcmp(env, "0") != 0;
  }();
  std::unique_lock<std::mutex> guard(mutex);
  for (;;) {
    work.wait(guard, has_transactions);
    for (auto& p : pipes) {
      if (!p.count) continue;
      const Transaction t = p.pending[0];
      const uint64_t live = p.generation;
      const uint64_t start_ns = commpage::absolute_time();
      // Pipelined double/triple-buffered handoff: when WindowServer flips to a
      // new IOSurface (t.surface != p.last_surface), the previous front buffer
      // has already finished readback, so completing early lets WindowServer
      // render frame N+1 into another surface in parallel with cpu_reads(N).
      // p.count stays held until cpu_reads(N) finishes, so WindowServer cannot
      // recycle t.surface before its download completes.
      const bool early_done = early_complete_enabled && t.cookie != 0 && t.surface != 0 &&
                              p.last_surface != 0 && t.surface != p.last_surface;
      if (early_done) complete(p, t, start_ns);
      p.presenting = true;
      guard.unlock();
      // This can wait for the command queue. Do not hold the pipe mutex over
      // a GPU wait. The panel takes a separate reference when it reads a frame.
      // Apfelkern: retire a missed transaction as for a missing surface,
      // without switching the front buffer to unconfirmed pixels.
      const bool ready = t.surface && iosurface::cpu_reads(t.surface);
      const uint64_t flip_ns = commpage::absolute_time();
      guard.lock();
      uint32_t old_front = 0;
      if (p.active && p.generation == live && ready) {
        present(t.id, t.surface, false, nullptr, 0, &old_front, p.head, /*pre_read=*/true);
        static uint64_t since = flip_ns, frames = 0, read_ns = 0, read_max_ns = 0, early_cnt = 0, q2_cnt = 0;
        static uint64_t vbl_base = g_vbl_count.load(std::memory_order_relaxed);
        ++frames;
        if (early_done) ++early_cnt;
        if (p.count >= 2) ++q2_cnt;
        const uint64_t dur = flip_ns > start_ns ? (flip_ns - start_ns) : 0;
        read_ns += dur;
        if (dur > read_max_ns) read_max_ns = dur;
        if (flip_ns - since >= 1000000000ull) {
          const uint64_t vbls = g_vbl_count.load(std::memory_order_relaxed) - vbl_base;
          logf("Intel pipe: %llu frames (%llu ms) vbl=%llu early=%llu q2=%llu readback_avg_us=%llu readback_max_us=%llu (surf %u)",
               (unsigned long long)frames, (unsigned long long)((flip_ns - since) / 1000000),
               (unsigned long long)vbls, (unsigned long long)early_cnt, (unsigned long long)q2_cnt,
               (unsigned long long)(read_ns / frames / 1000),
               (unsigned long long)(read_max_ns / 1000), t.surface);
          since = flip_ns; frames = read_ns = read_max_ns = early_cnt = q2_cnt = 0;
          vbl_base = g_vbl_count.load(std::memory_order_relaxed);
        }
      }
      guard.unlock();
      if (old_front) iosurface::unhold(old_front);
      if (t.surface) iosurface::unhold(t.surface);
      guard.lock();
      if (!p.active || p.generation != live) continue;
      p.presenting = false;
      if (ready && t.surface) p.last_surface = t.surface;
      const uint64_t shown = commpage::absolute_time();
      if (!early_done) complete(p, t, shown);
      else progress.notify_all();
      if (--p.count) {
        p.pending[0] = p.pending[1];
        if (!p.pending[0].surface) {
          complete(p, p.pending[0], shown);
          p.count = 0;
        }
      }
    }
  }
}

bool start() {
  if (running) return true;
  pthread_t present_thread, vbl_thread;
  if (create_host_thread(&present_thread, nullptr, refresh, nullptr) != 0) return false;
  if (create_host_thread(&vbl_thread, nullptr, vbl_refresh, nullptr) != 0) {
    pthread_detach(present_thread);
    return false;
  }
  pthread_detach(present_thread);
  pthread_detach(vbl_thread);
  running = true;
  return true;
}

int32_t method(uint64_t key, uint32_t selector, const std::vector<uint64_t>& in,
               const std::string& bytes, std::vector<uint64_t>& out, std::vector<uint8_t>& data,
               uint64_t ool_addr, uint64_t ool_size, uint64_t& written, uint32_t wake,
               const std::vector<uint64_t>& refs) {
  if (selector == 2) {
    constexpr char caps[] = "<dict><key>DisplayPipeSupported</key><true/>"
                            "<key>TransactionsSupported</key><true/></dict>";
    if (ool_addr && ool_size) {
      if (sizeof caps > ool_size) return kIOReturnNoSpace;
      if (!vm::range_in_guest(ool_addr, sizeof caps)) return kIOReturnBadArgument;
      memcpy(reinterpret_cast<void*>(ool_addr), caps, sizeof caps);
      written = sizeof caps;
      data.clear();
    } else {
      if (sizeof caps > data.size()) return kIOReturnNoSpace;
      data.assign(caps, caps + sizeof caps);
    }
    return 0;
  }
  if (selector == 1 || selector == 5 || selector == 6 || selector > 9) return kIOReturnUnsupported;
  std::unique_lock<std::mutex> guard(mutex);
  Pipe* p = find(key);
  if (selector == 0) {
    if (in.size() != 1 || out.size() != 1) return kIOReturnBadArgument;
    const uint32_t index = static_cast<uint32_t>(in[0]);
    const unsigned head = index == UINT32_MAX ? 0u : index;
    if (head >= intel_display::count()) return kIOReturnBadArgument;
    if (p && p->head != head && (p->count || p->waiting || p->begun)) return kBusy;
    if (!p) {
      for (auto& slot : pipes)
        if (!slot.active) { p = &slot; break; }
      if (!p) return kIOReturnNoResources;
      p->key = key;
      p->generation = ++generation;
      p->active = true;
    }
    p->head = head;
    out[0] = 1;  // Accelerator ID published for the Intel framebuffer.
    ILOG(kMissing, "Intel pipe: associated display %u, accelerator 1", head);
    return 0;
  }
  if (!p) return kNotAttached;
  const uint64_t live = p->generation;
  auto closed = [&] { return !p->active || p->generation != live; };
  switch (selector) {
    case 3: {
      if (bytes.size() != 24 || !wake || refs.size() < 3 || refs.size() > 8) return kIOReturnBadArgument;
      const uint32_t kind = word(bytes, 16);
      if (kind > 1) return kIOReturnBadArgument;
      Registration r{};
      r.port = wake;
      memcpy(r.refs, refs.data(), refs.size() * sizeof(uint64_t));
      r.callback = wide(bytes, 0);
      r.refcon = wide(bytes, 8);
      if (kind == 1) {
        if (p->events.port) return kBusy;
        p->events = r;
      } else {
        if (p->waiting == 4 || !start()) return kIOReturnNoResources;
        p->vbl[p->waiting++] = r;
        vbl_work.notify_one();
      }
      return 0;
    }
    case 4:
      if (out.size() != 1) return kIOReturnBadArgument;
      if (++p->issued == 0) { p->issued = 1; p->completed = 0; }
      out[0] = p->begun = p->issued;
      return 0;
    case 7:
      return bytes.empty() ? 0 : kIOReturnUnsupported;
    case 8: {
      if (bytes.size() != 0x118 && bytes.size() != 0x108) return kIOReturnBadArgument;
      Transaction t{word(bytes, 0x10), 0, wide(bytes, 0x100)};
      if (!p->completion_words) p->completion_words = bytes.size() == 0x108 ? 8 : 11;
      if (word(bytes, 0x18) == 1) t.surface = word(bytes, 0x20);
      if (!progress.wait_for(guard, std::chrono::seconds(5), [&] { return closed() || p->count < 2; }))
        return kTimeout;
      if (closed()) return kNotAttached;
      if (p->begun == t.id) p->begun = 0;
      if (p->logged++ < 8)
        ILOG(kMissing, "Intel pipe: transaction %u, plane %u, surface %u, cookie %s, %u words",
             t.id, word(bytes, 0x18), t.surface, t.cookie ? "yes" : "no", p->completion_words);
      if (t.surface) {
        iosurface::Props layout{};
        void* base = nullptr;
        if (!iosurface::hold(t.surface, &layout, &base)) {
          ILOG(kMissing, "Intel pipe: surface %u unavailable", t.surface);
          t.surface = 0;
        }
      }
      if (!t.surface && !p->count) {
        complete(*p, t, commpage::absolute_time());
        return 0;
      }
      if (!start()) {
        if (t.surface) iosurface::unhold(t.surface);
        return kIOReturnNoResources;
      }
      p->pending[p->count++] = t;
      work.notify_one();
      return 0;
    }
    case 9: {
      if (bytes.size() != 12) return kIOReturnBadArgument;
      const uint32_t id = word(bytes, 0);
      if (!id || id > p->issued) return kIOReturnBadArgument;
      if (id == p->begun) return kNotReady;
      if (!progress.wait_for(guard, std::chrono::milliseconds(word(bytes, 8)),
                             [&] { return closed() || p->completed >= id; })) return kTimeout;
      return closed() ? kNotAttached : 0;
    }
    default:
      return kIOReturnUnsupported;
  }
}

}  // namespace intel_pipe
