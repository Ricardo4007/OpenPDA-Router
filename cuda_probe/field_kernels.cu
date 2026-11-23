// Offline-compiled copy of the field kernels.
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
