// GPU cost field: NVRTC + the CUDA driver API, no nvcc, no MSVC.
//
// `field.hpp` declares the CPU entry point (`compute_field`).  This header adds
// the GPU entry point that the CPU module calls when it wants the field on the
// device.  Everything here is optional: if NVRTC, the driver or the device is
// missing, `gpu_available()` is false and `compute_field_gpu` returns false so
// the caller can fall back to the CPU Dijkstra.
#pragma once

#include <cstdint>
#include <span>

#include "openpda/field.hpp"

namespace openpda {

/// Computes the same field as `compute_field(spec, targets, dist, false, stats)`
/// on the GPU.  Returns false without writing `dist` when the GPU path is not
/// usable (no device, no NVRTC, a failed launch, ...) or when `spec` asks for
/// something the kernel does not implement (`allowed_layers != 0xFF`,
/// `permissive_via`, a non-null `allow` mask, a restricted `layer_dirs`); the
/// caller must then run the CPU version.
///
/// The cost model is the one in `field.hpp`.  One point that header leaves open
/// is pinned down here, because it changes the integers:
///
///   * a planar move `u -> v` costs `w + entry(v)`, where `w` is 10
///     (orthogonal) or 14 (diagonal) and `entry(v)` is `rip_pen + hist[v]` when
///     `occ[v]` is neither 0 nor `net`, else 0.  `fixed[v]` makes the move
///     impossible; the source cell is never re-charged.
///   * a via move `u -> v` (same `x,y`, the other layer) costs `via_cost` and
///     no `entry()`; it needs `via_ok[x,y]` (or the net's own copper together
///     with `via_ok_fixed[x,y]`), every layer unfixed, and both cells passable.
///   * `spec.window`, when `valid()`, keeps cells outside it at `kDistInf`.
///     A cell is inside when its column lies in
///     `[clamp(floor(x0/cell), 0, W-1), clamp(floor(x1/cell), 0, W-1)]` and the
///     same for rows.  A zero-size rectangle (`x1 == x0`) is therefore a
///     legitimate one-cell window, and a rectangle hanging off the board is
///     clamped to the last row/column -- exactly as `compute_field_cpu` does.
bool compute_field_gpu(const FieldSpec& spec, std::span<const std::int32_t> targets,
                       std::uint32_t* dist, FieldStats* stats);

}  // namespace openpda
