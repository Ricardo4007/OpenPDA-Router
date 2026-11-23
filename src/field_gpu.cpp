// GPU cost field: NVRTC + the CUDA driver API, loaded with LoadLibraryA /
// GetProcAddress.  No nvcc (it needs cl.exe), no import library, no cuda.h.
//
// Algorithm: delta-stepping.  Every relaxation whose result falls inside the
// current bucket window `[level*delta, (level+1)*delta)` goes back into the
// same bucket's work list (the "light" side: 10, 14 and most cell entries); a
// result beyond the window is parked in `loose` (the heavy frontier) and is
// promoted only once the bucket drains.  Bucket, promotion and the termination
// decision all live on the device: one launch is one bucket round, and the last
// block to finish performs the promotion with the standard
// "__threadfence + atomic counter" handshake.  The host therefore never sits on
// the critical path (no per-round readback, no per-round allocation).
//
// Correctness: every strict improvement of dist[v] either enters the next work
// list (deduplicated by a per-node generation tag) or the loose list, and both
// are drained to emptiness before the kernel reports done.  When it does, no
// edge can lower any cell any more, so `dist` is the least fixpoint of the
// Bellman equations with non-negative weights, which is the exact Dijkstra
// distance.  That fixpoint is unique, hence the result is deterministic.
#include "openpda/field_gpu.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <type_traits>
#include <vector>

#include "openpda/field.hpp"

namespace openpda {

// SASS compiled ahead of time by nvcc (`tools/gen_cubin.ps1`).
// Loading it costs ~0.06 ms against 11-89 ms of NVRTC, and the shipped
// exe no longer needs nvrtc64_*.dll at all when the blob applies.
#include "field_cubin.inc"

namespace {

// ---------------------------------------------------------------- ABI types
// Hand-rolled so no CUDA header is required (include is the only include
// path the build uses, and cuda.h lives in the toolkit).
using CUresult = int;
using CUdevice = int;
using CUcontext = void*;
using CUmodule = void*;
using CUfunction = void*;
using CUstream = void*;
using CUevent = void*;
using CUdeviceptr = unsigned long long;
using nvrtcResult = int;
using nvrtcProgram = void*;

constexpr CUresult kCuSuccess = 0;
constexpr nvrtcResult kNvrtcSuccess = 0;

constexpr int kAttrSmCount = 16;
constexpr int kAttrCcMajor = 75;
constexpr int kAttrCcMinor = 76;

constexpr unsigned kDefaultDelta = 1024;  // bucket width, tuned; see the report
constexpr unsigned kThreads = 256;
constexpr unsigned kBlocksPerSm = 4;
constexpr int kBatchRounds = 64;         // rounds enqueued between host checks
constexpr size_t kMaxRounds = 200'000;   // safety cap; a real field needs ~W+H

// ------------------------------------------------------------------- kernels
// Kept as text: NVRTC compiles it at startup for the device's own sm_XX.
const char* const kKernelSource = R"CUDA(// Offline-compiled copy of the field kernels.
//
// The three kernels below (fg_prep, fg_seed, fg_round) are copied VERBATIM from
// the kKernelSource raw string in src/field_gpu.cpp (lines 70..373).
// Nothing in the kernel bodies was changed; only this header comment and the
// include below are new.  Keeping them byte-identical is what makes the
// load-time comparison in ../CUDA_OFFLINE.md meaningful.

// ---- exact cost field, delta-stepping -------------------------------------
// Control block in device memory (index : meaning)
//   0 cnt_f   entries in the current work list
//   1 cnt_n   entries in the next work list
//   2 cnt_l   entries in the loose (heavy) list
//   3 thr     top of the current bucket window, (level+1)*delta
//   4 level   current bucket
//   5 done    1 = dist is a fixpoint, stop launching
//   6 gen     generation tag stamped on nodes queued for the next round
//   7 blocks  blocks-finished counter for the last-block handshake
//   8 work    node relaxations performed so far (statistics)
//   9 bad     1 = a work list overflowed (defensive, never seen in practice)
//  10 sel     0 = frontier is bufA, 1 = frontier is bufB
//  11 lsel    0 = loose is looseA, 1 = loose is looseB
#define FG_INF 0xFFFFFFFFu
#define FG_LIM 0xFFFFFF00u
#define FG_NCTL 16u

__device__ __forceinline__ unsigned fg_minu(unsigned a, unsigned b) { return a < b ? a : b; }

// cellcost[v] = FG_INF when v may not be entered, else the extra cost of
// entering it (rip_pen + hist, or 0).
extern "C" __global__ void fg_prep(
    const unsigned char* __restrict__ occ,
    const unsigned char* __restrict__ fixd,
    const unsigned char* __restrict__ viaok,
    const unsigned char* __restrict__ viafixed,
    const unsigned short* __restrict__ hist,
    unsigned* __restrict__ cellcost,
    unsigned char* __restrict__ viaflag,
    unsigned net, unsigned rip, unsigned allow_via, unsigned allow_rip, unsigned W,
    unsigned n, unsigned n2, unsigned L,
    unsigned wx0, unsigned wy0, unsigned wx1, unsigned wy1)
{
  const unsigned stride = blockDim.x * gridDim.x;
  const unsigned gid = blockIdx.x * blockDim.x + threadIdx.x;
  for (unsigned i = gid; i < n2; i += stride) {
    const unsigned rem = i % n;
    const unsigned y = rem / W;
    const unsigned x = rem - y * W;
    unsigned c;
    if (x < wx0 || x > wx1 || y < wy0 || y > wy1) {
      c = FG_INF;
    } else {
      // Must match the CPU's passable()/enter_cost() exactly:
      //   conflict (255)              -> impassable
      //   free, or this net's copper  -> enterable at 0, even when it is a pad
      //   another net's soft copper   -> enterable at rip_pen + hist
      //   another net's pad/drill     -> impassable
      const unsigned char o = occ[i];
      if (o == 255u) c = FG_INF;
      else if (o == (unsigned char)net) c = 0u;
      // A fixed cell is a pad or a hole; only its own net may enter it.  A
      // net-0 pad is painted as free in `occ`, so testing `o == 0` first would
      // let the field route straight through a mounting hole.
      else if (fixd[i]) c = FG_INF;
      else if (o == 0u) c = 0u;
      // `allow_rip == 0` makes foreign copper a wall, not a price.  A huge
      // rip_pen is not enough: the value still fits under FG_LIM.
      else if (!allow_rip) c = FG_INF;
      else c = rip + (unsigned)hist[i];
    }
    cellcost[i] = c;
  }
  for (unsigned i = gid; i < n; i += stride) {
    const unsigned y = i / W;
    const unsigned x = i - y * W;
    // A through via touches every copper layer, so it may sit here only when no
    // layer holds a pad, hole or the board edge at this cell.  The net's own
    // copper is the one exception, matching the CPU `own_here` case (bridging a
    // stub), but only where `viafixed` says the via also clears every pad and
    // hole: that plane is exactly `Grid::via_ok_fixed`.
    bool any_fixed = false;
    bool own = false;
    bool conflict = false;
    for (unsigned l = 0; l < L; ++l) {
      any_fixed = any_fixed || fixd[l * n + i] != 0u;
      own = own || occ[l * n + i] == net;
      conflict = conflict || occ[l * n + i] == 255u;
    }
    const bool own_ok = own && viafixed[i] != 0u;
    const bool ok = allow_via && !any_fixed && !conflict && (viaok[i] || own_ok) &&
                    x >= wx0 && x <= wx1 && y >= wy0 && y <= wy1;
    viaflag[i] = (unsigned char)(ok ? 1u : 0u);
  }
}

// Seeds: dist = 0, and the initial work list is the target cells themselves.
extern "C" __global__ void fg_seed(
    const unsigned* __restrict__ seeds, unsigned ns,
    const unsigned* __restrict__ cellcost,
    unsigned* __restrict__ dist,
    unsigned* __restrict__ bufA,
    unsigned* __restrict__ ctl)
{
  const unsigned i = blockIdx.x * blockDim.x + threadIdx.x;
  if (i >= ns) return;
  const unsigned t = seeds[i];
  (void)cellcost;  // seeding is decided on the host
  dist[t] = 0u;
  const unsigned slot = atomicAdd(&ctl[0], 1u);
  bufA[slot] = t;
}

// One bucket round.  Nine threads share each frontier node, one per edge, so a
// thin wavefront still gives the machine nine times more warps to hide latency
// with.  The last block to finish performs the bucket transition below.
extern "C" __global__ void fg_round(
    unsigned W, unsigned H, unsigned N, unsigned L, unsigned via_cost, unsigned delta, unsigned cap,
    const unsigned* __restrict__ cellcost,
    const unsigned char* __restrict__ viaflag,
    unsigned* __restrict__ dist,
    unsigned* __restrict__ tag,
    unsigned* __restrict__ inl,
    unsigned* bufA, unsigned* bufB,
    unsigned* looseA, unsigned* looseB,
    unsigned* ctl)
{
  __shared__ bool s_last;
  __shared__ unsigned s_red[256];
  __shared__ unsigned s_keep;
  __shared__ unsigned s_cn, s_cl, s_bn, s_bp;
  __shared__ unsigned s_next[256];
  __shared__ unsigned s_loose[256];

  if (ctl[5]) return;                       // already a fixpoint: nothing to do

  const unsigned tid = threadIdx.x;
  const unsigned nf = ctl[0];
  const unsigned thr = ctl[3];
  const unsigned gen = ctl[6];
  unsigned* fr = ctl[10] ? bufB : bufA;
  unsigned* nx = ctl[10] ? bufA : bufB;
  unsigned* lo = ctl[11] ? looseB : looseA;
  unsigned* ls = ctl[11] ? looseA : looseB;

  const unsigned stride = blockDim.x * gridDim.x;
  const unsigned blockStart = blockIdx.x * blockDim.x;
  // One thread per edge, so a thin wavefront still fills the machine: eight
  // spatial edges plus one through-via edge per *other* copper layer (L-1).
  const unsigned edges = 8u + (L - 1u);
  const unsigned items = nf * edges;
  const unsigned iters = (items > blockStart) ? (items - blockStart + stride - 1u) / stride : 0u;

  for (unsigned k = 0; k < iters; ++k) {
    if (threadIdx.x == 0u) { s_cn = 0u; s_cl = 0u; }
    __syncthreads();
    const unsigned t = blockStart + k * stride + tid;
    const bool active = (t < items);
    const unsigned i = active ? t / edges : 0u;
    const unsigned u = active ? fr[i] : 0u;
    const unsigned du = active ? dist[u] : FG_INF;
    const bool live = active && du < FG_LIM;
    const unsigned layer = u / N;
    const unsigned rem = u - layer * N;
    const unsigned y = rem / W;
    const unsigned x = rem - y * W;
    const unsigned base = layer * N;

    const unsigned e = active ? (t - i * edges) : 0u;
    {
      int dx = 0, dy = 0;
      unsigned w = 10u;
      bool via = false;
      switch (e) {
        case 0: dx = 1; break;
        case 1: dx = -1; break;
        case 2: dy = 1; break;
        case 3: dy = -1; break;
        case 4: dx = 1; dy = 1; w = 14u; break;
        case 5: dx = 1; dy = -1; w = 14u; break;
        case 6: dx = -1; dy = 1; w = 14u; break;
        case 7: dx = -1; dy = -1; w = 14u; break;
        default: via = true; break;
      }
      unsigned v = 0u, c = FG_INF;
      if (live) {
        if (!via) {
          const int px = (int)x + dx, py = (int)y + dy;
          if (px >= 0 && px < (int)W && py >= 0 && py < (int)H) {
            v = base + (unsigned)py * W + (unsigned)px;
            c = cellcost[v];
          }
        } else {
          // e == 8, 9, ... maps to the 1st, 2nd, ... layer after `layer`, so a
          // frontier node has one via edge per other layer.
          const unsigned other = (layer + 1u + (e - 8u)) % L;
          if (viaflag[rem]) { v = other * N + rem; c = cellcost[v]; w = via_cost; }
        }
      }

      bool want_next = false, want_loose = false;
      if (live && c <= FG_LIM) {
        const unsigned t0 = du + w;              // du < FG_LIM, w <= 150: no wrap
        if (c <= FG_LIM - t0) {
          const unsigned d = t0 + c;
          if (d < FG_LIM && d < dist[v]) {
            const unsigned old = atomicMin(&dist[v], d);
            if (d < old) {
              // `tag` marks "already queued for the next round", `inl` marks
              // "already in the loose list".  They must stay separate: one cell
              // can be tagged and still be moved from loose to next.
              if (d < thr) {
                if (atomicExch(&tag[v], gen) != gen) want_next = true;
              } else if (!inl[v]) {
                inl[v] = 1u;
                want_loose = true;
              }
            }
          }
        }
      }

      // Appends go through shared memory: a shared atomic is a few cycles,
      // while the old per-warp bump on ctl[1] was ~600 same-address atomics per
      // round and dominated the round time.  One global reservation per block
      // per pass keeps the list dense.
      if (want_next) {
        const unsigned pos = atomicAdd(&s_cn, 1u);
        if (pos < 256u) s_next[pos] = v;      // s_next has one slot per thread
        else ctl[9] = 1u;
      }
      if (want_loose) {
        const unsigned pos = atomicAdd(&s_cl, 1u);
        if (pos < 256u) s_loose[pos] = v;
        else ctl[9] = 1u;
      }
    }
    // flush this pass's appends: one global reservation per list per block
    __syncthreads();
    if (tid == 0u) {
      s_bn = s_cn ? atomicAdd(&ctl[1], s_cn) : 0u;
      s_bp = s_cl ? atomicAdd(&ctl[2], s_cl) : 0u;
    }
    __syncthreads();
    for (unsigned j = tid; j < s_cn && j < 256u; j += blockDim.x) {
      const unsigned slot = s_bn + j;
      if (slot < cap) nx[slot] = s_next[j];
      else ctl[9] = 1u;
    }
    for (unsigned j = tid; j < s_cl && j < 256u; j += blockDim.x) {
      const unsigned slot = s_bp + j;
      if (slot < cap) lo[slot] = s_loose[j];
      else ctl[9] = 1u;
    }
    __syncthreads();
  }

  // ---- last block: bucket transition ---------------------------------------
  // Every thread fences its own appends, then the barrier makes sure the whole
  // block is done before thread 0 publishes it.  Without the barrier thread 0
  // can retire the block while its other warps are still appending, and the
  // transition then under-counts `ctl[1]` (silently dropping work).
  if (tid == 0u && blockIdx.x == 0u) atomicAdd(&ctl[8], nf);
  __threadfence();
  __syncthreads();
  if (tid == 0u) {
    const unsigned nb = atomicAdd(&ctl[7], 1u);
    s_last = (nb == gridDim.x - 1u);
    if (s_last) ctl[7] = 0u;
  }
  __syncthreads();
  if (!s_last) return;

  unsigned cn = ctl[1];
  if (cn == 0u) {
    const unsigned cl = ctl[2];
    if (cl == 0u) {
      if (tid == 0u) { ctl[0] = 0u; ctl[5] = 1u; }
      return;
    }
    // Promote every loose entry the widened window now covers.
    unsigned mn = FG_INF;
    for (unsigned k = tid; k < cl; k += blockDim.x) mn = fg_minu(mn, dist[lo[k]]);
    s_red[tid] = mn;
    __syncthreads();
    for (unsigned s = blockDim.x >> 1; s > 0u; s >>= 1) {
      if (tid < s) s_red[tid] = fg_minu(s_red[tid], s_red[tid + s]);
      __syncthreads();
    }
    if (tid == 0u) {
      unsigned lvl = ctl[4] + 1u;
      const unsigned nl = s_red[0] / delta;
      if (nl > lvl) lvl = nl;
      if (lvl > FG_LIM / delta) lvl = FG_LIM / delta;   // defensive clamp
      ctl[4] = lvl;
      const unsigned long long top = (unsigned long long)(lvl + 1u) * delta;
      ctl[3] = (top >= (unsigned long long)FG_LIM) ? FG_LIM : (unsigned)top;
      s_keep = 0u;
    }
    __syncthreads();
    const unsigned thr2 = ctl[3];
    for (unsigned k = tid; k < cl; k += blockDim.x) {
      const unsigned u2 = lo[k];
      if (dist[u2] < thr2) {
        // `tag == gen` here really does mean "already in nx this round".
        if (atomicExch(&tag[u2], gen) != gen) {
          const unsigned slot = atomicAdd(&ctl[1], 1u);
          if (slot < cap) nx[slot] = u2;
          else ctl[9] = 1u;
        }
        inl[u2] = 0u;
      } else {
        const unsigned slot = atomicAdd(&s_keep, 1u);
        if (slot < cap) ls[slot] = u2;
        else ctl[9] = 1u;
      }
    }
    __syncthreads();
    if (tid == 0u) {
      ctl[2] = s_keep;
      ctl[11] ^= 1u;                    // the kept entries now live in `ls`
    }
    __syncthreads();
    cn = ctl[1];
  }

  if (tid == 0u) {
    if (cn != 0u) {
      ctl[0] = cn;
      ctl[1] = 0u;
      ctl[10] ^= 1u;                    // next becomes the frontier
      ctl[6] = gen + 1u;
    } else {
      ctl[0] = 0u;
      ctl[5] = 1u;
    }
  }
}
)CUDA";

// -------------------------------------------------------------------- loader
template <class Fn>
std::add_pointer_t<Fn> sym(HMODULE h, const char* name) {
  using F = std::add_pointer_t<Fn>;
  static_assert(sizeof(F) == sizeof(void*));
  void* p = reinterpret_cast<void*>(GetProcAddress(h, name));
  F f = nullptr;
  if (p) std::memcpy(&f, &p, sizeof f);
  return f;
}

const char* const kDriverNames[] = {"nvcuda.dll", "C:\\Windows\\System32\\nvcuda.dll"};
const char* const kNvrtcNames[] = {"nvrtc64_130_0.dll", "nvrtc64_134_0.dll", "nvrtc64_133_0.dll",
                                   "nvrtc64_120_0.dll"};
const char* const kNvrtcPaths[] = {"D:\\ProgramFiles\\CUDA\\bin\\x64\\nvrtc64_130_0.dll",
                                   "D:\\ProgramFiles\\CUDA\\bin\\x64\\nvrtc64_134_0.dll",
                                   "D:\\ProgramFiles\\CUDA\\bin\\x64\\nvrtc64_133_0.dll",
                                   "D:\\ProgramFiles\\CUDA\\bin\\x64\\nvrtc64_120_0.dll"};
const char* const kBuiltinNames[] = {"nvrtc-builtins64_134.dll", "nvrtc-builtins64_133.dll",
                                     "nvrtc-builtins64_130.dll", "nvrtc-builtins64_120.dll"};

struct DriverApi {
  CUresult (*init)(unsigned) = nullptr;
  CUresult (*deviceGetCount)(int*) = nullptr;
  CUresult (*deviceGet)(CUdevice*, int) = nullptr;
  CUresult (*deviceGetName)(char*, int, CUdevice) = nullptr;
  CUresult (*deviceGetAttribute)(int*, int, CUdevice) = nullptr;
  CUresult (*devicePrimaryCtxRetain)(CUcontext*, CUdevice) = nullptr;
  CUresult (*ctxSetCurrent)(CUcontext) = nullptr;
  CUresult (*moduleLoadDataEx)(CUmodule*, const void*, unsigned, int*, void**) = nullptr;
  CUresult (*moduleGetFunction)(CUfunction*, CUmodule, const char*) = nullptr;
  CUresult (*moduleUnload)(CUmodule) = nullptr;
  CUresult (*memAlloc)(CUdeviceptr*, size_t) = nullptr;
  CUresult (*memFree)(CUdeviceptr) = nullptr;
  CUresult (*memHostAlloc)(void**, size_t, unsigned) = nullptr;
  CUresult (*memFreeHost)(void*) = nullptr;
  CUresult (*memcpyHtoDAsync)(CUdeviceptr, const void*, size_t, CUstream) = nullptr;
  CUresult (*memcpyDtoHAsync)(void*, CUdeviceptr, size_t, CUstream) = nullptr;
  CUresult (*memsetD32Async)(CUdeviceptr, unsigned, size_t, CUstream) = nullptr;
  CUresult (*streamCreate)(CUstream*, unsigned) = nullptr;
  CUresult (*streamSynchronize)(CUstream) = nullptr;
  CUresult (*streamDestroy)(CUstream) = nullptr;
  CUresult (*launchKernel)(CUfunction, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned,
                           unsigned, CUstream, void**, void**) = nullptr;
  CUresult (*getErrorName)(CUresult, const char**) = nullptr;
  CUresult (*eventCreate)(CUevent*, unsigned) = nullptr;
  CUresult (*eventRecord)(CUevent, CUstream) = nullptr;
  CUresult (*eventElapsed)(float*, CUevent, CUevent) = nullptr;
  CUresult (*eventDestroy)(CUevent) = nullptr;
};

struct NvrtcApi {
  nvrtcResult (*version)(int*, int*) = nullptr;
  nvrtcResult (*createProgram)(nvrtcProgram*, const char*, const char*, int, const char* const*,
                               const char* const*) = nullptr;
  nvrtcResult (*compileProgram)(nvrtcProgram, int, const char* const*) = nullptr;
  nvrtcResult (*destroyProgram)(nvrtcProgram*) = nullptr;
  nvrtcResult (*getProgramLogSize)(nvrtcProgram, size_t*) = nullptr;
  nvrtcResult (*getProgramLog)(nvrtcProgram, char*) = nullptr;
  nvrtcResult (*getPTXSize)(nvrtcProgram, size_t*) = nullptr;
  nvrtcResult (*getPTX)(nvrtcProgram, char*) = nullptr;
  nvrtcResult (*getCUBINSize)(nvrtcProgram, size_t*) = nullptr;
  nvrtcResult (*getCUBIN)(nvrtcProgram, char*) = nullptr;
  const char* (*errorString)(nvrtcResult) = nullptr;
};

struct Bufs {
  int N = 0;
  int L = 0;
  CUdeviceptr raw = 0;      // occ | fixed | via_ok | via_ok_fixed | hist
  CUdeviceptr cellcost = 0, viaflag = 0, dist = 0, tag = 0, inl = 0;
  CUdeviceptr a = 0, b = 0, la = 0, lb = 0, ctl = 0, seeds = 0;
  size_t seedsCap = 0;
  // Device copy of the grid image.  Kept next to the buffers it describes so
  // `free_bufs` can invalidate it; function-local statics survived
  // `gpu_shutdown()` and made the next call read freed memory.
  //
  // `uploaded_grid`/`uploaded_version` are *not* a validity proof: every fresh
  // Grid starts at `version == 0`, and a second `Grid` can occupy the same
  // address (a stack slot reused by the next `route()` call, or the next test
  // frame).  That pair therefore only selects the fast path; before skipping
  // the upload the staged host image is compared byte for byte against the
  // grid, which is what makes the cache sound.
  const void* uploaded_grid = nullptr;
  std::uint64_t uploaded_version = ~std::uint64_t{0};
  bool planes_uploaded = false;   // `pinGrid` mirrors what `raw` holds
  size_t planes_n2 = 0;           // plane geometry the staged image was built for
  /// A3: host shadow of the packed cell plane that `raw` holds.  `planes_match`
  /// compares it against `Grid::cells` (one memcmp instead of unpacking), which
  /// keeps the soundness proof of the upload cache intact for a 4-byte cell.
  std::vector<std::uint32_t> uploaded_cells;
};

struct Session {
  bool tried = false;
  bool ok = false;
  bool broken = false;      // a call failed: never touch the device again
  std::string err;          // precise diagnostic when !ok
  std::string desc;
  bool from_blob = false;   // kernel came from the embedded cubin, not NVRTC
  int ccMajor = 0, ccMinor = 0, smCount = 0;
  unsigned delta = kDefaultDelta;
  HMODULE hDriver = nullptr;
  HMODULE hNvrtc = nullptr;
  CUcontext ctx = nullptr;
  CUmodule mod = nullptr;
  CUfunction kPrep = nullptr, kSeed = nullptr, kRound = nullptr;
  CUstream stream = nullptr;
  DriverApi drv{};
  NvrtcApi nvrtc{};
  Bufs bufs;
  void* pinGrid = nullptr;
  size_t pinGridCap = 0;
  void* pinDist = nullptr;
  size_t pinDistCap = 0;
  unsigned pinCtl[16] = {};
};

std::mutex g_mu;
Session g_s;

std::string cu_err(CUresult r) {
  const char* n = nullptr;
  if (g_s.drv.getErrorName && g_s.drv.getErrorName(r, &n) == kCuSuccess && n) return n;
  return "CUresult " + std::to_string(r);
}

std::string nv_err(nvrtcResult r) {
  if (g_s.nvrtc.errorString) {
    const char* s = g_s.nvrtc.errorString(r);
    if (s) return s;
  }
  return "nvrtcResult " + std::to_string(r);
}

void fail(Session& s, const std::string& why) {
  s.ok = false;
  s.err = why;
  std::fprintf(stderr, "openpda/field_gpu: %s\n  (GPU path disabled, CPU fallback will run)\n",
               why.c_str());
}

std::string dir_of(HMODULE h) {
  char path[MAX_PATH] = {};
  if (!h || GetModuleFileNameA(h, path, MAX_PATH) == 0) return {};
  std::string p(path);
  const size_t cut = p.find_last_of("\\/");
  return cut == std::string::npos ? std::string() : p.substr(0, cut);
}

// Preload the DLL NVRTC opens lazily by bare name.  CUDA's bin directory is not
// on PATH here, so `LoadLibraryA("nvrtc-builtins64_134.dll")` from inside nvrtc
// fails unless that exact image is already in the process.
bool preload_builtins(const std::string& dir) {
  if (dir.empty()) return false;
  bool any = false;
  for (const char* n : kBuiltinNames) {
    const std::string full = dir + "\\" + n;
    if (LoadLibraryA(full.c_str())) any = true;
  }
  return any;
}


namespace {

/// FNV-1a over the kernel source.  The cubin is only trusted when this matches
/// the constant recorded when it was generated, so editing `kKernelSource`
/// falls back to NVRTC instead of running yesterday's kernel.
[[nodiscard]] std::uint64_t fnv1a64(const char* text) {
  std::uint64_t h = 0xCBF29CE484222325ull;
  for (const unsigned char* p = reinterpret_cast<const unsigned char*>(text); *p != 0; ++p) {
    h ^= *p;
    h *= 0x100000001B3ull;
  }
  return h;
}

constexpr std::uint64_t kCubinSourceHash = 0x496F6BA6E7A7EDA9ull;
constexpr int kCubinCcMajor = 8;
constexpr int kCubinCcMinor = 9;

}  // namespace

// Compile kKernelSource for this device and load it.  Prefers real SASS
// (cubin, needs no PTX JIT at load time), falls back to PTX.
//
// `OPENPDA_GPU_KERNEL` selects the path so the two can be proven equivalent:
//   unset/`blob`  embedded SASS when the hash matches, else NVRTC
//   `nvrtc`       skip the blob and let NVRTC build a cubin
//   `ptx`         skip the blob and NVRTC's cubin, force the PTX + JIT path
bool build_kernel(Session& s, std::string& why) {
  const char* kenv = std::getenv("OPENPDA_GPU_KERNEL");
  const bool want_blob = kenv == nullptr || std::strcmp(kenv, "blob") == 0;
  const bool want_nvrtc_cubin = kenv == nullptr || std::strcmp(kenv, "ptx") != 0;

  // Tier 1: the embedded SASS, when it was built from this exact source and for
  // this exact compute capability.
  if (want_blob && s.ccMajor == kCubinCcMajor && s.ccMinor == kCubinCcMinor &&
      fnv1a64(kKernelSource) == kCubinSourceHash) {
    CUmodule mod = nullptr;
    if (s.drv.moduleLoadDataEx(&mod, kCubin, 0, nullptr, nullptr) == kCuSuccess) {
      s.mod = mod;
      // The handles must be resolved here too: returning early with them null is
      // what produced `cuLaunchKernel: CUDA_ERROR_INVALID_HANDLE`.
      const char* blob_names[3] = {"fg_prep", "fg_seed", "fg_round"};
      CUfunction* blob_fns[3] = {&s.kPrep, &s.kSeed, &s.kRound};
      bool resolved = true;
      for (int i = 0; i < 3 && resolved; ++i) {
        if (s.drv.moduleGetFunction(blob_fns[i], s.mod, blob_names[i]) != kCuSuccess) {
          resolved = false;
        }
      }
      if (resolved) {
        s.from_blob = true;
        s.desc += " cubin-blob/sm_" + std::to_string(s.ccMajor) + std::to_string(s.ccMinor);
        return true;
      }
      s.drv.moduleUnload(mod);
      s.mod = nullptr;
      s.kPrep = s.kSeed = s.kRound = nullptr;
    }
  }

  const std::string arch = "sm_" + std::to_string(s.ccMajor) + std::to_string(s.ccMinor);
  const std::string arch_ptx = "compute_" + std::to_string(s.ccMajor) + std::to_string(s.ccMinor);

  std::string log;
  std::vector<char> image;
  bool is_cubin = false;
  bool have = false;

  for (int attempt = 0; attempt < 2 && !have; ++attempt) {
    const bool want_cubin = (attempt == 0);
    if (want_cubin && !want_nvrtc_cubin) continue;
    if (want_cubin && (!s.nvrtc.getCUBIN || !s.nvrtc.getCUBINSize)) continue;
    if (!want_cubin && (!s.nvrtc.getPTX || !s.nvrtc.getPTXSize)) continue;

    const std::string a = std::string("--gpu-architecture=") + (want_cubin ? arch : arch_ptx);
    const char* opts[] = {a.c_str(), "--std=c++17"};
    nvrtcProgram prog = nullptr;
    nvrtcResult rc = s.nvrtc.createProgram(&prog, kKernelSource, "openpda_field.cu", 0, nullptr,
                                           nullptr);
    if (rc != kNvrtcSuccess) {
      why = "nvrtcCreateProgram: " + nv_err(rc);
      continue;
    }
    rc = s.nvrtc.compileProgram(prog, 2, opts);
    log.clear();
    size_t logSize = 0;
    if (s.nvrtc.getProgramLogSize(prog, &logSize) == kNvrtcSuccess && logSize > 1) {
      std::vector<char> buf(logSize + 1, '\0');
      if (s.nvrtc.getProgramLog(prog, buf.data()) == kNvrtcSuccess) log.assign(buf.data());
    }
    if (rc != kNvrtcSuccess) {
      why = "nvrtcCompileProgram(" + a + "): " + nv_err(rc) + "\n  NVRTC log: " + log;
      if (s.nvrtc.destroyProgram) s.nvrtc.destroyProgram(&prog);
      continue;
    }
    size_t size = 0;
    rc = want_cubin ? s.nvrtc.getCUBINSize(prog, &size) : s.nvrtc.getPTXSize(prog, &size);
    if (rc != kNvrtcSuccess || size == 0) {
      why = std::string(want_cubin ? "nvrtcGetCUBINSize: " : "nvrtcGetPTXSize: ") + nv_err(rc);
      if (s.nvrtc.destroyProgram) s.nvrtc.destroyProgram(&prog);
      continue;
    }
    image.assign(size, 0);
    rc = want_cubin ? s.nvrtc.getCUBIN(prog, image.data()) : s.nvrtc.getPTX(prog, image.data());
    if (s.nvrtc.destroyProgram) s.nvrtc.destroyProgram(&prog);
    if (rc != kNvrtcSuccess) {
      why = std::string(want_cubin ? "nvrtcGetCUBIN: " : "nvrtcGetPTX: ") + nv_err(rc);
      continue;
    }
    is_cubin = want_cubin;
    have = true;
  }
  if (!have) return false;
  if (!is_cubin) image.push_back('\0');

  CUresult cr = s.drv.moduleLoadDataEx(&s.mod, image.data(), 0, nullptr, nullptr);
  if (cr != kCuSuccess) {
    why = std::string("cuModuleLoadDataEx(") + (is_cubin ? "cubin" : "ptx") + "): " + cu_err(cr);
    return false;
  }
  const char* names[3] = {"fg_prep", "fg_seed", "fg_round"};
  CUfunction* fns[3] = {&s.kPrep, &s.kSeed, &s.kRound};
  for (int i = 0; i < 3; ++i) {
    cr = s.drv.moduleGetFunction(fns[i], s.mod, names[i]);
    if (cr != kCuSuccess) {
      why = std::string("cuModuleGetFunction(") + names[i] + "): " + cu_err(cr);
      return false;
    }
  }
  s.desc += (is_cubin ? " cubin/" : " ptx/") + arch;
  if (!log.empty()) std::fprintf(stderr, "openpda/field_gpu: NVRTC log: %s\n", log.c_str());
  return true;
}

bool init_locked(Session& s) {
  if (s.tried) return s.ok;
  s.tried = true;

  for (const char* n : kDriverNames) {
    s.hDriver = LoadLibraryA(n);
    if (s.hDriver) break;
  }
  if (!s.hDriver) {
    fail(s, std::string("LoadLibraryA(nvcuda.dll) failed for every name; GetLastError=") +
                std::to_string((long long)GetLastError()));
    return false;
  }
  for (const char* n : kNvrtcNames) {
    s.hNvrtc = LoadLibraryA(n);
    if (s.hNvrtc) break;
  }
  if (!s.hNvrtc) {
    for (const char* p : kNvrtcPaths) {
      s.hNvrtc = LoadLibraryA(p);
      if (s.hNvrtc) break;
    }
  }
  if (!s.hNvrtc) {
    fail(s, std::string("LoadLibraryA failed for nvrtc64_130_0, 134_0, 133_0, 120_0 and the "
                        "absolute CUDA paths; GetLastError=") +
                std::to_string((long long)GetLastError()));
    return false;
  }
  preload_builtins(dir_of(s.hNvrtc));

  DriverApi& d = s.drv;
  d.init = sym<CUresult(unsigned)>(s.hDriver, "cuInit");
  d.deviceGetCount = sym<CUresult(int*)>(s.hDriver, "cuDeviceGetCount");
  d.deviceGet = sym<CUresult(CUdevice*, int)>(s.hDriver, "cuDeviceGet");
  d.deviceGetName = sym<CUresult(char*, int, CUdevice)>(s.hDriver, "cuDeviceGetName");
  d.deviceGetAttribute = sym<CUresult(int*, int, CUdevice)>(s.hDriver, "cuDeviceGetAttribute");
  d.devicePrimaryCtxRetain = sym<CUresult(CUcontext*, CUdevice)>(s.hDriver, "cuDevicePrimaryCtxRetain");
  d.ctxSetCurrent = sym<CUresult(CUcontext)>(s.hDriver, "cuCtxSetCurrent");
  d.moduleLoadDataEx = sym<CUresult(CUmodule*, const void*, unsigned, int*, void**)>(s.hDriver, "cuModuleLoadDataEx");
  d.moduleGetFunction = sym<CUresult(CUfunction*, CUmodule, const char*)>(s.hDriver, "cuModuleGetFunction");
  d.moduleUnload = sym<CUresult(CUmodule)>(s.hDriver, "cuModuleUnload");
  d.memAlloc = sym<CUresult(CUdeviceptr*, size_t)>(s.hDriver, "cuMemAlloc_v2");
  if (!d.memAlloc) d.memAlloc = sym<CUresult(CUdeviceptr*, size_t)>(s.hDriver, "cuMemAlloc");
  d.memFree = sym<CUresult(CUdeviceptr)>(s.hDriver, "cuMemFree_v2");
  if (!d.memFree) d.memFree = sym<CUresult(CUdeviceptr)>(s.hDriver, "cuMemFree");
  d.memHostAlloc = sym<CUresult(void**, size_t, unsigned)>(s.hDriver, "cuMemHostAlloc");
  d.memFreeHost = sym<CUresult(void*)>(s.hDriver, "cuMemFreeHost");
  d.memcpyHtoDAsync = sym<CUresult(CUdeviceptr, const void*, size_t, CUstream)>(s.hDriver, "cuMemcpyHtoDAsync_v2");
  d.memcpyDtoHAsync = sym<CUresult(void*, CUdeviceptr, size_t, CUstream)>(s.hDriver, "cuMemcpyDtoHAsync_v2");
  d.memsetD32Async = sym<CUresult(CUdeviceptr, unsigned, size_t, CUstream)>(s.hDriver, "cuMemsetD32Async");
  d.streamCreate = sym<CUresult(CUstream*, unsigned)>(s.hDriver, "cuStreamCreate");
  d.streamSynchronize = sym<CUresult(CUstream)>(s.hDriver, "cuStreamSynchronize");
  d.streamDestroy = sym<CUresult(CUstream)>(s.hDriver, "cuStreamDestroy_v2");
  d.launchKernel = sym<CUresult(CUfunction, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned,
                                unsigned, CUstream, void**, void**)>(s.hDriver, "cuLaunchKernel");
  d.getErrorName = sym<CUresult(CUresult, const char**)>(s.hDriver, "cuGetErrorName");
  d.eventCreate = sym<CUresult(CUevent*, unsigned)>(s.hDriver, "cuEventCreate");
  d.eventRecord = sym<CUresult(CUevent, CUstream)>(s.hDriver, "cuEventRecord");
  d.eventElapsed = sym<CUresult(float*, CUevent, CUevent)>(s.hDriver, "cuEventElapsedTime");
  d.eventDestroy = sym<CUresult(CUevent)>(s.hDriver, "cuEventDestroy_v2");

  const char* missing = nullptr;
  if (!d.init) missing = "cuInit";
  else if (!d.deviceGet) missing = "cuDeviceGet";
  else if (!d.deviceGetAttribute) missing = "cuDeviceGetAttribute";
  else if (!d.devicePrimaryCtxRetain) missing = "cuDevicePrimaryCtxRetain";
  else if (!d.ctxSetCurrent) missing = "cuCtxSetCurrent";
  else if (!d.moduleLoadDataEx) missing = "cuModuleLoadDataEx";
  else if (!d.moduleGetFunction) missing = "cuModuleGetFunction";
  else if (!d.memAlloc) missing = "cuMemAlloc_v2";
  else if (!d.memFree) missing = "cuMemFree_v2";
  else if (!d.memHostAlloc) missing = "cuMemHostAlloc";
  else if (!d.memcpyHtoDAsync) missing = "cuMemcpyHtoDAsync_v2";
  else if (!d.memcpyDtoHAsync) missing = "cuMemcpyDtoHAsync_v2";
  else if (!d.memsetD32Async) missing = "cuMemsetD32Async";
  else if (!d.streamCreate) missing = "cuStreamCreate";
  else if (!d.streamSynchronize) missing = "cuStreamSynchronize";
  else if (!d.launchKernel) missing = "cuLaunchKernel";
  if (missing) {
    fail(s, std::string("GetProcAddress(nvcuda.dll, \"") + missing + "\") failed");
    return false;
  }

  NvrtcApi& n = s.nvrtc;
  n.version = sym<nvrtcResult(int*, int*)>(s.hNvrtc, "nvrtcVersion");
  n.createProgram = sym<nvrtcResult(nvrtcProgram*, const char*, const char*, int, const char* const*, const char* const*)>(s.hNvrtc, "nvrtcCreateProgram");
  n.compileProgram = sym<nvrtcResult(nvrtcProgram, int, const char* const*)>(s.hNvrtc, "nvrtcCompileProgram");
  n.destroyProgram = sym<nvrtcResult(nvrtcProgram*)>(s.hNvrtc, "nvrtcDestroyProgram");
  n.getProgramLogSize = sym<nvrtcResult(nvrtcProgram, size_t*)>(s.hNvrtc, "nvrtcGetProgramLogSize");
  n.getProgramLog = sym<nvrtcResult(nvrtcProgram, char*)>(s.hNvrtc, "nvrtcGetProgramLog");
  n.getPTXSize = sym<nvrtcResult(nvrtcProgram, size_t*)>(s.hNvrtc, "nvrtcGetPTXSize");
  n.getPTX = sym<nvrtcResult(nvrtcProgram, char*)>(s.hNvrtc, "nvrtcGetPTX");
  n.getCUBINSize = sym<nvrtcResult(nvrtcProgram, size_t*)>(s.hNvrtc, "nvrtcGetCUBINSize");
  n.getCUBIN = sym<nvrtcResult(nvrtcProgram, char*)>(s.hNvrtc, "nvrtcGetCUBIN");
  n.errorString = sym<const char*(nvrtcResult)>(s.hNvrtc, "nvrtcGetErrorString");
  const char* nmissing = nullptr;
  if (!n.createProgram) nmissing = "nvrtcCreateProgram";
  else if (!n.compileProgram) nmissing = "nvrtcCompileProgram";
  else if (!n.getProgramLogSize) nmissing = "nvrtcGetProgramLogSize";
  else if (!n.getPTXSize) nmissing = "nvrtcGetPTXSize";
  if (nmissing) {
    fail(s, std::string("GetProcAddress(nvrtc, \"") + nmissing + "\") failed");
    return false;
  }

  CUresult cr = d.init(0u);
  if (cr != kCuSuccess) {
    fail(s, "cuInit(0): " + cu_err(cr));
    return false;
  }
  CUdevice dev = 0;
  int ndev = 0;
  if (d.deviceGetCount) d.deviceGetCount(&ndev);
  cr = d.deviceGet(&dev, 0);
  if (cr != kCuSuccess) {
    fail(s, "cuDeviceGet(0): " + cu_err(cr) + " (device count " + std::to_string(ndev) + ")");
    return false;
  }
  char name[256] = {};
  if (d.deviceGetName) d.deviceGetName(name, (int)sizeof name, dev);
  d.deviceGetAttribute(&s.ccMajor, kAttrCcMajor, dev);
  d.deviceGetAttribute(&s.ccMinor, kAttrCcMinor, dev);
  d.deviceGetAttribute(&s.smCount, kAttrSmCount, dev);
  if (s.smCount <= 0) s.smCount = 1;

  cr = d.devicePrimaryCtxRetain(&s.ctx, dev);
  if (cr != kCuSuccess) {
    fail(s, "cuDevicePrimaryCtxRetain: " + cu_err(cr));
    return false;
  }
  cr = d.ctxSetCurrent(s.ctx);
  if (cr != kCuSuccess) {
    fail(s, "cuCtxSetCurrent: " + cu_err(cr));
    return false;
  }
  cr = d.streamCreate(&s.stream, 0u);
  if (cr != kCuSuccess) {
    fail(s, "cuStreamCreate: " + cu_err(cr));
    return false;
  }

  s.desc = std::string("\"") + name + "\" sm_" + std::to_string(s.ccMajor) +
           std::to_string(s.ccMinor) + ", " + std::to_string(s.smCount) + " SMs";
  std::string why;
  if (!build_kernel(s, why)) {
    fail(s, "kernel build failed: " + why);
    return false;
  }
  if (const char* env = std::getenv("OPENPDA_GPU_DELTA")) {
    const long v = std::strtol(env, nullptr, 10);
    if (v >= 1 && v <= 1'000'000) s.delta = (unsigned)v;
  }
  int vmaj = 0, vmin = 0;
  if (n.version) n.version(&vmaj, &vmin);
  s.desc = "NVRTC " + std::to_string(vmaj) + "." + std::to_string(vmin) + ", " + s.desc +
           ", delta=" + std::to_string(s.delta) + ", " +
           std::to_string(kBlocksPerSm * (unsigned)s.smCount) + "x" + std::to_string(kThreads) +
           " threads, 8+(L-1) edge stages, 4 device work lists";
  s.ok = true;
  s.err.clear();
  return true;
}

bool ensure_dev(CUdeviceptr& p, size_t bytes) {
  if (p) return true;
  if (g_s.drv.memAlloc(&p, bytes) != kCuSuccess) {
    p = 0;
    return false;
  }
  return true;
}

bool ensure_pinned(void** p, size_t& cap, size_t bytes, bool* reallocated = nullptr) {
  if (reallocated) *reallocated = false;
  if (cap >= bytes) return true;
  if (*p && g_s.drv.memFreeHost) g_s.drv.memFreeHost(*p);
  *p = nullptr;
  cap = 0;
  if (g_s.drv.memHostAlloc(p, bytes, 0u) != kCuSuccess) {
    *p = nullptr;
    return false;
  }
  // Touch every page now: the first memcpy into a freshly allocated pinned
  // buffer otherwise pays a few ms of page faults, which would show up as
  // "transfer time" in the benchmark.
  std::memset(*p, 0, bytes);
  cap = bytes;
  if (reallocated) *reallocated = true;
  return true;
}

// True when the staged image is still the grid's image.  This is the soundness
// test for the upload cache: a version counter cannot express "a different Grid
// object with the same address and the same counter value", and Grid::version
// restarts at 0 for every freshly built grid.  A3 keeps a packed host shadow of
// the cell plane (`staged_cells`), so the check is one memcmp of 4-byte cells
// instead of three plane comparisons, and it cannot collide.
bool planes_match(const unsigned char* pinned, const Grid& g, size_t n, size_t n2,
                  const std::vector<std::uint32_t>& staged_cells) {
  if (staged_cells.size() != n2) return false;
  if (std::memcmp(staged_cells.data(), g.cells.data(), n2 * sizeof(std::uint32_t)) != 0)
    return false;
  return std::memcmp(pinned + 2 * n2, g.via_ok.data(), n) == 0 &&
         std::memcmp(pinned + 2 * n2 + n, g.via_ok_fixed.data(), n) == 0;
}

void free_bufs(Bufs& b) {
  CUdeviceptr* all[] = {&b.raw,    &b.cellcost, &b.viaflag, &b.dist, &b.tag, &b.inl,
                        &b.a,      &b.b,        &b.la,      &b.lb,   &b.ctl, &b.seeds};
  for (CUdeviceptr* p : all) {
    if (*p && g_s.drv.memFree) g_s.drv.memFree(*p);
    *p = 0;
  }
  b.N = 0;
  b.seedsCap = 0;
  b.uploaded_grid = nullptr;
  b.uploaded_version = ~std::uint64_t{0};
  b.planes_uploaded = false;
  b.planes_n2 = 0;
  std::vector<std::uint32_t>().swap(b.uploaded_cells);
}

template <class... A>
bool launch(CUfunction f, unsigned gx, unsigned bx, A... as) {
  void* params[] = {const_cast<void*>(static_cast<const void*>(&as))...};
  const CUresult r = g_s.drv.launchKernel(f, gx, 1, 1, bx, 1, 1, 0u, g_s.stream, params, nullptr);
  if (r != kCuSuccess) {
    std::fprintf(stderr, "openpda/field_gpu: cuLaunchKernel: %s\n", cu_err(r).c_str());
    g_s.broken = true;
    return false;
  }
  return true;
}

bool mem_zero(CUdeviceptr p, size_t words32, unsigned value) {
  const CUresult r = g_s.drv.memsetD32Async(p, value, words32, g_s.stream);
  if (r != kCuSuccess) {
    std::fprintf(stderr, "openpda/field_gpu: cuMemsetD32Async: %s\n", cu_err(r).c_str());
    g_s.broken = true;
    return false;
  }
  return true;
}

bool copy_up(CUdeviceptr dst, const void* src, size_t bytes) {
  const CUresult r = g_s.drv.memcpyHtoDAsync(dst, src, bytes, g_s.stream);
  if (r != kCuSuccess) {
    std::fprintf(stderr, "openpda/field_gpu: cuMemcpyHtoDAsync: %s\n", cu_err(r).c_str());
    g_s.broken = true;
    return false;
  }
  return true;
}

// The delta-stepping round loop.  Rounds are enqueued in batches so the host
// only touches the control block once per kBatchRounds launches.
bool run_rounds(unsigned W, unsigned H, unsigned N, unsigned L, unsigned viaCost, unsigned blocks,
                unsigned* outRounds, unsigned long long* outWork, std::string& why) {
  Bufs& b = g_s.bufs;
  const int batchSize = kBatchRounds;
  const unsigned cap = (unsigned)(2 * (size_t)N + 4096);
  size_t round = 0;
  bool done = false;
  CUevent ev0 = nullptr, ev1 = nullptr;
  float gpuMs = 0.0f;
  if (g_s.drv.eventCreate) {
    g_s.drv.eventCreate(&ev0, 0u);
    g_s.drv.eventCreate(&ev1, 0u);
    g_s.drv.eventRecord(ev0, g_s.stream);
  }
  while (!done) {
    const int batch = (int)std::min<size_t>((size_t)batchSize, kMaxRounds - round);
    if (batch <= 0) {
      why = "round cap reached without reaching a fixpoint";
      return false;
    }
    for (int i = 0; i < batch; ++i) {
      if (!launch(g_s.kRound, blocks, kThreads, W, H, N, L, viaCost, g_s.delta, cap,
                  b.cellcost,
                  b.viaflag, b.dist, b.tag, b.inl, b.a, b.b, b.la, b.lb, b.ctl)) {
        why = "cuLaunchKernel(fg_round) failed";
        return false;
      }
      ++round;
    }
    const CUresult cr_copy =
        g_s.drv.memcpyDtoHAsync(g_s.pinCtl, b.ctl, sizeof g_s.pinCtl, g_s.stream);
    if (cr_copy != kCuSuccess) {
      why = "cuMemcpyDtoHAsync(ctl) failed: " + cu_err(cr_copy);
      g_s.broken = true;
      return false;
    }
    const CUresult cr_sync = g_s.drv.streamSynchronize(g_s.stream);
    if (cr_sync != kCuSuccess) {
      why = "cuStreamSynchronize failed: " + cu_err(cr_sync);
      g_s.broken = true;
      return false;
    }
    done = g_s.pinCtl[5] != 0u;

    if (g_s.pinCtl[9] != 0u) {
      why = "work list overflow";
      return false;
    }
  }
  if (ev1 && g_s.drv.eventRecord) {
    g_s.drv.eventRecord(ev1, g_s.stream);
    g_s.drv.streamSynchronize(g_s.stream);
    if (g_s.drv.eventElapsed) g_s.drv.eventElapsed(&gpuMs, ev0, ev1);
    if (g_s.drv.eventDestroy) { g_s.drv.eventDestroy(ev0); g_s.drv.eventDestroy(ev1); }
  }
  if (std::getenv("OPENPDA_GPU_TRACE")) {
    std::fprintf(stderr, "[trace] rounds gpu-busy %.2f ms (%zu rounds, %.2f us/round)\n",
                 (double)gpuMs, round, round ? (double)gpuMs * 1000.0 / (double)round : 0.0);
  }
  *outRounds = (unsigned)round;
  *outWork = g_s.pinCtl[8];
  return true;
}

}  // namespace

// -------------------------------------------------------------------- public
bool gpu_available() {
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_s.broken) return false;
  if (!init_locked(g_s)) return false;
  return g_s.ok;
}

const char* gpu_description() {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_s.tried) init_locked(g_s);
  if (g_s.ok) return g_s.desc.c_str();
  return g_s.err.empty() ? "gpu field: not initialized" : g_s.err.c_str();
}

void gpu_shutdown() {
  std::lock_guard<std::mutex> lk(g_mu);
  Session& s = g_s;
  free_bufs(s.bufs);
  if (s.pinGrid && s.drv.memFreeHost) s.drv.memFreeHost(s.pinGrid);
  if (s.pinDist && s.drv.memFreeHost) s.drv.memFreeHost(s.pinDist);
  s.pinGrid = nullptr;
  s.pinDist = nullptr;
  s.pinGridCap = 0;
  s.pinDistCap = 0;
  if (s.stream && s.drv.streamDestroy) s.drv.streamDestroy(s.stream);
  if (s.mod && s.drv.moduleUnload) s.drv.moduleUnload(s.mod);
  s.stream = nullptr;
  s.mod = nullptr;
  s.kPrep = s.kSeed = s.kRound = nullptr;
  s.ok = false;
  s.tried = false;
  s.broken = false;
  s.desc.clear();
  s.err.clear();
}

bool compute_field_gpu(const FieldSpec& spec, std::span<const std::int32_t> targets,
                       std::uint32_t* distOut, FieldStats* stats) {
  const auto t_start = std::chrono::steady_clock::now();
  if (!spec.grid || !distOut) return false;
  const Grid& g = *spec.grid;
  if (g.W <= 0 || g.H <= 0 || g.N != g.W * g.H || g.cell <= 0) return false;
  const size_t n = (size_t)g.N;
  const size_t n2 = static_cast<size_t>(g.L) * n;
  if (g.L < 1 || g.L > kMaxLayers) return false;   // keeps layer_dirs[] in range
  if (g.cells.size() < n2 || g.via_ok.size() < n || g.via_ok_fixed.size() < n) return false;
  // Cases the kernel does not implement.  `compute_field` already filters them
  // before calling, but a direct caller must get a refusal rather than a field
  // that silently differs from the CPU reference.
  if (spec.allowed_layers != 0xFF || spec.permissive_via || spec.allow != nullptr) return false;
  for (int l = 0; l < g.L; ++l) {
    if (spec.layer_dirs[(size_t)l] != 0xFF) return false;
  }

  std::lock_guard<std::mutex> lk(g_mu);
  if (g_s.broken || !init_locked(g_s) || !g_s.ok) return false;
  if (g_s.drv.ctxSetCurrent(g_s.ctx) != kCuSuccess) return false;

  const unsigned W = (unsigned)g.W, H = (unsigned)g.H, N = (unsigned)g.N;
  const unsigned blocks = (unsigned)std::min<size_t>(kBlocksPerSm * (size_t)g_s.smCount, 4096);

  // ---- window: inclusive cell indices; an empty rectangle means whole board
  //
  // This must reproduce `compute_field_cpu` exactly.  Two details matter:
  //   * a rect with `x1 == x0` is `valid()` but zero-width, and the CPU treats
  //     it as a legitimate one-cell window (the header documents this), so the
  //     GPU must not widen it to the whole board;
  //   * the CPU *clamps* an out-of-board rectangle to the last row/column
  //     instead of refusing the field, so a window hanging off the right or
  //     bottom edge still has to match cell for cell.
  unsigned wx0 = 0, wy0 = 0, wx1 = W - 1u, wy1 = H - 1u;
  {
    const Rect& r = spec.window;
    if (r.valid()) {
      const auto cell_of = [&](nm v) -> long long {
        const long long c = (long long)(v / g.cell);
        return c < 0 ? 0 : c;
      };
      const auto clamp_cell = [](long long c, unsigned lim) -> unsigned {
        return (unsigned)std::min<long long>(c, (long long)lim);
      };
      const long long cx0 = cell_of(r.x0), cx1 = cell_of(r.x1);
      const long long cy0 = cell_of(r.y0), cy1 = cell_of(r.y1);
      wx0 = clamp_cell(cx0, W - 1u);
      wx1 = clamp_cell(cx1, W - 1u);
      wy0 = clamp_cell(cy0, H - 1u);
      wy1 = clamp_cell(cy1, H - 1u);
      if (wx1 < wx0 || wy1 < wy0) {   // same fallback as the CPU
        wx0 = 0;
        wy0 = 0;
        wx1 = W - 1u;
        wy1 = H - 1u;
      }
    }
  }

  Bufs& b = g_s.bufs;
  if (b.N != g.N || b.L != g.L) {
    free_bufs(b);
    b.N = g.N;
    b.L = g.L;
  }
  const size_t bytes32 = n2 * sizeof(unsigned);
  const size_t listBytes = (n2 + 4096) * sizeof(unsigned);   // slack for list races
  // occ(2N) | fixed(2N) | via_ok(N) | hist(4N).  `hist` is u16, and N is odd for
  // a 1301-wide board, so its offset is rounded up to an even byte.
  // occ(L*N) | fixed(L*N) | via_ok(N) | via_ok_fixed(N) | hist(L*N * u16)
  const size_t histOff = (2 * n2 + 2 * n + 1) & ~size_t(1);
  const size_t rawBytes = histOff + n2 * sizeof(std::uint16_t);
  const bool alloc_ok =
      ensure_dev(b.raw, rawBytes) && ensure_dev(b.cellcost, bytes32) &&
      ensure_dev(b.viaflag, n) && ensure_dev(b.dist, bytes32) && ensure_dev(b.tag, bytes32) &&
      ensure_dev(b.inl, bytes32) && ensure_dev(b.a, listBytes) && ensure_dev(b.b, listBytes) &&
      ensure_dev(b.la, listBytes) && ensure_dev(b.lb, listBytes) &&
      ensure_dev(b.ctl, 16 * sizeof(unsigned));
  if (!alloc_ok) {
    std::fprintf(stderr, "openpda/field_gpu: cuMemAlloc failed for N=%d\n", g.N);
    g_s.broken = true;
    return false;
  }

  // ---- seeds
  std::vector<unsigned> seeds;
  seeds.reserve(std::min<size_t>(targets.size(), n2));
  for (const std::int32_t t : targets) {
    if (t < 0 || (size_t)t >= n2) continue;
    const int layer = t / g.N;
    if (((spec.allowed_layers >> layer) & 1u) == 0) continue;
    // A3: the packed word carries occ and fixed; read it once.
    const std::uint32_t cell = g.cells[(size_t)t];
    const std::uint8_t cell_occ = cell_word_occ(cell);
    if (cell_occ == kOccConflict) continue;
    if (cell_word_fixed(cell) != 0 && cell_occ != spec.net) continue;
    if (cell_occ != 0 && cell_occ != spec.net && !spec.allow_rip) continue;
    if (spec.allow != nullptr && spec.allow[(size_t)t] == 0) continue;
    // The window test uses the *derived cell window*, not the raw rectangle:
    // a window edge that is not cell-aligned still admits the cell it cuts
    // through, and that is what `compute_field_cpu` seeds.
    {
      const int x = (t % g.N) % g.W;
      const int y = (t % g.N) / g.W;
      if (x < (int)wx0 || x > (int)wx1 || y < (int)wy0 || y > (int)wy1) continue;
    }
    seeds.push_back((unsigned)t);
  }
  const size_t seedBytes = std::max<size_t>(seeds.size(), 1) * sizeof(unsigned);
  if (b.seedsCap < seedBytes) {
    if (b.seeds && g_s.drv.memFree) g_s.drv.memFree(b.seeds);
    b.seeds = 0;
    b.seedsCap = 0;
    if (!ensure_dev(b.seeds, seedBytes)) {
      g_s.broken = true;
      return false;
    }
    b.seedsCap = seedBytes;
  }

  const size_t gridBytes = histOff + n2 * sizeof(std::uint16_t);
  bool grid_pinned_moved = false;
  if (!ensure_pinned(&g_s.pinGrid, g_s.pinGridCap, std::max(gridBytes, seedBytes),
                     &grid_pinned_moved) ||
      !ensure_pinned(&g_s.pinDist, g_s.pinDistCap, bytes32)) {
    std::fprintf(stderr, "openpda/field_gpu: cuMemHostAlloc failed\n");
    g_s.broken = true;
    return false;
  }
  if (grid_pinned_moved) {
    // The staged image (and its packed shadow) is gone; the next upload rebuilds
    // both, because `cache_hint_matches` requires `planes_uploaded`.
    b.planes_uploaded = false;
    b.uploaded_cells.clear();
  }

  // ---- upload: raw grid image, seed list and the control block
  //
  // The occupancy planes only change when a commit lands, so they are kept on
  // the device and re-uploaded only when they actually differ.  Without this
  // every field paid a ~9 MB copy, which made the GPU path slower than the CPU
  // one on this board even where its kernels won.
  //
  // `(Grid address, version)` is only a *hint*, never the proof: a freshly
  // built Grid starts at version 0, and a second Grid can reuse the same
  // address (a stack slot reused by the next `route()` call, or the next test
  // frame).  Keying on that pair alone made a new board read the previous
  // board's occupancy planes -- that was the windowed-field mismatch E0 caught.
  // So a matching hint still has to confirm the staged host image byte for
  // byte, and a differing hint uploads straight away without the comparison.
  auto* pg = static_cast<unsigned char*>(g_s.pinGrid);
  const bool cache_hint_matches =
      b.planes_uploaded && b.uploaded_grid == static_cast<const void*>(&g) &&
      b.uploaded_version == g.version && b.planes_n2 == n2;
  const bool need_upload = !cache_hint_matches || !planes_match(pg, g, n, n2, b.uploaded_cells);
  if (need_upload) {
    // Unpack the packed cells into the separate planes the kernel reads:
    //   occ(L*N) | fixed(L*N) | via_ok(N) | via_ok_fixed(N) | hist(L*N * u16)
    // The unpack runs only when the cells changed, i.e. once per upload.
    unsigned char* const occ_dst = pg;
    unsigned char* const fix_dst = pg + n2;
    unsigned char* const hist_dst = pg + histOff;
    for (size_t i = 0; i < n2; ++i) {
      const std::uint32_t c = g.cells[i];
      occ_dst[i] = cell_word_occ(c);
      fix_dst[i] = cell_word_fixed(c);
      const std::uint16_t h = cell_word_hist(c);
      std::memcpy(hist_dst + 2 * i, &h, sizeof h);
    }
    std::memcpy(pg + 2 * n2, g.via_ok.data(), n);
    std::memcpy(pg + 2 * n2 + n, g.via_ok_fixed.data(), n);
    b.uploaded_cells.assign(g.cells.begin(), g.cells.begin() + static_cast<std::ptrdiff_t>(n2));
  }

  const unsigned nseeds = (unsigned)seeds.size();
  if (need_upload && !copy_up(b.raw, pg, gridBytes)) return false;
  if (need_upload) {
    b.uploaded_grid = static_cast<const void*>(&g);
    b.uploaded_version = g.version;
    b.planes_n2 = n2;
    b.planes_uploaded = true;
  }
  if (nseeds != 0 && !copy_up(b.seeds, seeds.data(), (size_t)nseeds * sizeof(unsigned))) {
    return false;
  }

  std::memset(g_s.pinCtl, 0, sizeof g_s.pinCtl);
  g_s.pinCtl[3] = g_s.delta;   // thr = (level+1)*delta at level 0
  g_s.pinCtl[6] = 1u;          // first generation tag
  if (!copy_up(b.ctl, g_s.pinCtl, sizeof g_s.pinCtl)) return false;

  // ---- device work (one stream; the batch loop syncs every 64 rounds)
  if (!mem_zero(b.dist, n2, 0xFFFFFFFFu)) return false;
  if (!mem_zero(b.tag, n2, 0u)) return false;
  if (!mem_zero(b.inl, n2, 0u)) return false;
  if (std::getenv("OPENPDA_GPU_TRACE")) {
    // Everything above is enqueued on the stream; the sync is only to attribute
    // the upload phase separately from the round loop.
    g_s.drv.streamSynchronize(g_s.stream);
  }

  const unsigned net = (unsigned)spec.net;
  const unsigned allow_via = spec.allow_via ? 1u : 0u;
  if (std::getenv("OPENPDA_PREP_DEBUG"))
    std::fprintf(stderr,
                 "prep args: net=%u W=%u n=%u n2=%u window=%u..%u,%u..%u rip=%u allow_via=%u\n",
                 static_cast<unsigned>(spec.net), static_cast<unsigned>(W), static_cast<unsigned>(n),
                 static_cast<unsigned>(n2), static_cast<unsigned>(wx0), static_cast<unsigned>(wx1),
                 static_cast<unsigned>(wy0), static_cast<unsigned>(wy1), spec.rip_pen,
                 static_cast<unsigned>(allow_via ? 1 : 0));
  if (!launch(g_s.kPrep, blocks, kThreads,
              static_cast<CUdeviceptr>(b.raw), static_cast<CUdeviceptr>(b.raw + n2),
              static_cast<CUdeviceptr>(b.raw + 2 * n2),
              static_cast<CUdeviceptr>(b.raw + 2 * n2 + n),
              static_cast<CUdeviceptr>(b.raw + histOff),
              static_cast<CUdeviceptr>(b.cellcost), static_cast<CUdeviceptr>(b.viaflag), net,
              spec.rip_pen, allow_via, spec.allow_rip ? 1u : 0u, W, N, (unsigned)n2,
              (unsigned)g.L, wx0, wy0, wx1, wy1)) {
    return false;
  }
  if (nseeds != 0) {
    // The seed pass must cover every seed.  Clamping its grid to the round
    // kernel's `blocks` silently dropped the tail of the list: the device probe
    // showed `seeds with dist!=0 after fg_seed: 1110/25792, first idx=24576`,
    // i.e. exactly 96 blocks * 256 threads, everything past that never seeded.
    const unsigned sblocks = (unsigned)(((size_t)nseeds + kThreads - 1u) / kThreads);
    if (!launch(g_s.kSeed, sblocks ? sblocks : 1u, kThreads, static_cast<CUdeviceptr>(b.seeds),
                nseeds, static_cast<CUdeviceptr>(b.cellcost), static_cast<CUdeviceptr>(b.dist),
                static_cast<CUdeviceptr>(b.a), static_cast<CUdeviceptr>(b.ctl))) {
      return false;
    }
  }

  if (std::getenv("OPENPDA_GPU_PROBE")) {
    // Two checks, one run: (a) did the seed list reach the device intact, and
    // (b) is every seed's distance really zero straight after `fg_seed`?  If
    // (a) is clean and (b) is clean, any later non-zero value is corruption in
    // the round loop; if (b) fails, the kernel never saw the index.
    g_s.drv.streamSynchronize(g_s.stream);
    std::vector<unsigned> back(nseeds ? nseeds : 1, 0u);
    if (nseeds != 0)
      g_s.drv.memcpyDtoHAsync(back.data(), b.seeds, (size_t)nseeds * 4, g_s.stream);
    g_s.drv.streamSynchronize(g_s.stream);
    int diff = 0;
    for (unsigned i = 0; i < nseeds; ++i)
      if (back[i] != seeds[i]) ++diff;
    std::fprintf(stderr, "gpu probe: nseeds=%u upload mismatches=%d (dev0=%u host0=%u)\n",
                 nseeds, diff, nseeds ? back[0] : 0u, nseeds ? seeds[0] : 0u);

    std::vector<unsigned> dd(n2, 0u);
    g_s.drv.memcpyDtoHAsync(dd.data(), b.dist, (size_t)n2 * 4, g_s.stream);
    g_s.drv.streamSynchronize(g_s.stream);
    int nz = 0;
    unsigned first = 0;
    for (unsigned i = 0; i < nseeds; ++i)
      if (dd[seeds[i]] != 0u) {
        if (nz == 0) first = i;
        ++nz;
      }
    std::fprintf(stderr,
                 "gpu probe: seeds with dist!=0 after fg_seed: %d/%u (first idx=%u seed=%u "
                 "dist=%u)\n",
                 nz, nseeds, nz ? first : 0u, nz ? seeds[first] : 0u,
                 nz ? dd[seeds[first]] : 0u);
  }

  unsigned rounds = 0;
  unsigned long long work = 0;
  std::string why;
  const auto ms_since = [](std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
  };
  if (std::getenv("OPENPDA_GPU_TRACE")) {
    g_s.drv.streamSynchronize(g_s.stream);
    const auto t_now = std::chrono::steady_clock::now();
    std::fprintf(stderr, "[trace] upload+prep+seed %.2f ms (%.1f MB up)\n",
                 std::chrono::duration<double, std::milli>(t_now - t_start).count(),
                 (double)gridBytes / 1e6);
  }
  const auto t_round = std::chrono::steady_clock::now();
  if (!run_rounds(W, H, N, (unsigned)g.L, allow_via ? spec.via_cost : 0u, blocks, &rounds, &work, why)) {
    std::fprintf(stderr, "openpda/field_gpu: %s\n  (GPU path disabled, CPU fallback will run)\n",
                 why.c_str());
    g_s.broken = true;
    return false;
  }

  const CUresult down = g_s.drv.memcpyDtoHAsync(g_s.pinDist, b.dist, bytes32, g_s.stream);
  if (down != kCuSuccess) {
    std::fprintf(stderr, "openpda/field_gpu: cuMemcpyDtoHAsync(dist): %s\n", cu_err(down).c_str());
    g_s.broken = true;
    return false;
  }
  if (g_s.drv.streamSynchronize(g_s.stream) != kCuSuccess) {
    g_s.broken = true;
    return false;
  }
  std::memcpy(distOut, g_s.pinDist, bytes32);

  const auto t_end = std::chrono::steady_clock::now();
  const double ms = std::chrono::duration<double, std::milli>(t_end - t_start).count();
  if (stats) {
    stats->gpu = true;
    stats->backend = "gpu-delta";
    stats->relaxations = work;
    stats->ms = ms;
  }
  if (std::getenv("OPENPDA_GPU_TRACE")) {
    std::fprintf(stderr,
                 "[trace] N=%d rounds=%u levels=%u relaxations=%llu rounds %.2f ms, "
                 "download+total %.2f ms (%.1f MB up, %.1f MB down)\n",
                 g.N, rounds, g_s.pinCtl[4], work, ms_since(t_round), ms_since(t_start),
                 (double)gridBytes / 1e6, (double)bytes32 / 1e6);
  }
  return true;
}

}  // namespace openpda
