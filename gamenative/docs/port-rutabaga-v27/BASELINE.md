# BASELINE — the driver this port is measured against

P0.2 asks for a recorded baseline, because every later claim in this port ("no regression", "same
fault", "faster", "fewer mappings") is a comparison, and comparisons against a baseline nobody wrote
down are not comparisons. This file is that record.

Measurements are of the **artefacts as shipped**, not of a source tree: `.so` bytes are what the device
loads, and three of the drivers below were built by other people or by other sessions.

## The three references

| | vendor reference | R2 (pre-port shipping build) | R5 (current shipping build, rebased) |
|---|---|---|---|
| `.so` | `Turnip-Rutabaga-v3/libvulkan_freedreno.so`, installed as `Rutabaga-26.10.10` | `GN-Turnip_v27.0.0-R2.zip` | `GN-Turnip_v27.0.0-R5.zip` |
| mesa version | `26.3.0-devel git-b00479181d` | `27.0.0-devel git-55823cb5a4` | `27.0.0-devel git-d3a66ca524` |
| branch | — (vendor build) | `rutabaga-27.0.0`, before P7/P8 | `rutabaga-27.0.0` on `5719eb72fdf`, after P1-P8 |
| md5 | `781061c5fbde0c349bf29726e5c77140` | `08dd3bac379f3937153a71bb55dc556e` | `8a248d4d87334e595ae40f9522dc6795` |
| BuildID | `f2660cd1a22183b909486c5a88da298507f06a36` | `c62822e4e3a2a2678fe23258ca52119974c217a3` | `5bad75e4180a743cfa837695e54f83f4e6456626` |
| file size | 17 927 672 | 8 436 592 | 10,141,784 (stripped with `--strip-debug`, `.symtab` kept) |
| `.text` | `0x4041a8` | `0x3ea8b8` | `0x404680` |
| `.rodata` | `0x88928c` | `0x2ec104` | `0x3003ec` |

The vendor's `.text`/`.rodata` are 3× and 4.6× ours because it carries every chip generation and its
assertion strings; size comparison between the two is not meaningful. R2 → current is.

## Marker greps

`strings -a <so> | grep -c <marker>`:

| marker | vendor | R2 | current | meaning |
|---|---|---|---|---|
| `shader_suballoc` | 1 | 0 | 2 | P7's separate shader suballocator (vendor layout) |
| `pipeline_suballoc` | 1 | 1 | 2 | pre-existing pipeline suballocator |
| `mesh_aqe_memory` | 1 | 0 | 1 | P6's device-wide AQE BO |
| `tu_disable_mesh_shader` | 1 | 0 | 0 | the vendor's mesh kill switch — **we use env vars instead, deliberately** |
| `VK_EXT_mesh_shader` | 1 | 1 | 1 | extension name string present in all three; presence is not advertisement |

Absence of `VK_EXT_mesh_shader` from a build is therefore not a useful marker — check the device's
extension list instead (see below).

## Device-level baseline

Device: Odin 3 (`sun`), Adreno 830 (`Adreno830`, gen8000), Android kernel
`6.6.87-android15-8-maybe-dirty-4k`, kgsl hwsched (`gen8_hwsched_probe`), `vm.max_map_count = 65530`.

| measurement | value | how |
|---|---|---|
| vendor extension count | **180**, no `VK_EXT_mesh_shader` | `mesh-smoke` device enumeration |
| our extension count, no `TU_MESH` | 178 (179 with `TU_MESH=1`) | same |
| our `meshShader`/`taskShader` | `0/0` unset, `1/0` with `TU_MESH`, `1/1` with `TU_MESH=1 TU_TASK=1` | same |
| `gpufaults` counter | index 1 of `/sys/class/kgsl/kgsl-3d0/gpufaults`; read before and after every run | sysfs |
| PBZ (Steam 4115450) precache ceiling, R2 | ~44 791–63 663 mappings, did not complete reliably | `/proc/<pid>/maps` |
| PBZ precache ceiling, current tree | peak **46 793–48 000**, settles ~38 000, precache completes | same |
| PBZ main menu, current tree | **59.6 fps**, GPU 54 %, `gpufaults` unchanged | gameplay run |
| suballocator map churn before the fix | **+517 × 131 072 B VMAs per minute** | `maps` diff over 60 s |

These are single-run device numbers on one unit; they bound the behaviour, they are not a benchmark.
Anything tighter needs a repeat.

## What the vendor actually advertises

The extension list is the port's only parity target that is not a guess, so the two lists were diffed
on the device (`mesh-smoke … --exts`, both drivers, same unit, same loader):

| | vendor | ours (`TU_MESH=1`) |
|---|---|---|
| extension count | **180** | 179 (178 unset, 180 with `TU_MESH=1 TU_COOPMAT=1`) |
| `VK_EXT_mesh_shader` | **absent** | present under `TU_MESH` |
| `VK_KHR_cooperative_matrix` | **present**, N up to 64 | present only under `TU_COOPMAT`, **N=16 only** (64x64 and 64x32 exceed the 32 KiB shared budget and are not advertised) |
| `VK_KHR_fragment_shader_barycentric` | **present** | present under `TU_BARYCENTRIC`; weights verified numerically, `PerVertexKHR` refused |
| `VK_EXT_frame_boundary` | present | absent |
| vendor-only, upstream drift | `VK_EXT_astc_decode_mode`, `VK_EXT_depth_range_unrestricted`, `VK_EXT_fragment_shader_interlock` | — |
| ours-only, upstream drift | — | `VK_EXT_conservative_rasterization`, `VK_EXT_hdr_metadata`, `VK_QCOM_rotated_copy_commands`, `VK_VALVE_buffer_device_address_allocation_alignment` |

Two consequences that change the item ordering the plan assumed:

* **P6/P8 are beyond parity.** The reference driver on this device does not advertise
  `VK_EXT_mesh_shader` at all, so no title running on GameHub's driver can reach a mesh pipeline — the
  vendor's AQE path is unexercised code in the thing we are porting *from*. Combined with the dispatch
  fault (HANDOFF), P6 is not a parity gap and cannot be validated against the reference; it is an
  optional feature that does not work yet.
* **P4 and P5 are the real gaps, in the opposite direction.** The vendor ships cooperative matrix and
  fragment-shader barycentric; we ship neither by default. P5 exists behind `TU_COOPMAT`, and P4's ir3
  lowering (`ir3_nir_lower_barycentric_coord_at_offset`, in `ir3_nir.c`) has no advertisement at all —
  so the barycentric work is reachable only through core `InterpolationFunction`, not through the
  extension the vendor exposes.

`VK_EXT_frame_boundary` is a third vendor-only extension, not covered by the plan's inventory.

## Mesh/task matrix at this baseline (device)

| mode | result |
|---|---|
| plain mesh | `MESH-NO-OUTPUT` — pipeline created, draw produced nothing |
| `--task` (launch 1,1,1) | `TASK-REFUSED -8` — the designed refusal |
| `--task-noemit` | `TASK-ACCEPTED` |
| no `TU_MESH` | `NO-MESH-EXTENSION` |

`--task-noemit` only works against an **unstripped** build: the harness resolves
`vk_icdGetInstanceProcAddr` through `.symtab`, so `--strip-all` turns every case into
`no vk_icdGetInstanceProcAddr in .symtab`. A stripped `.so` left in `/data/local/tmp/turnip` once
produced a phantom `PIPELINE-FAILED -8`; check the file's mtime against the build before believing a
failure.

## What this baseline does *not* have

- **No reproducibility check.** P0.2's gate asks for the same md5 from a second build of the same
  commit. Not run — the builds here are incremental in one configured build directory, and the
  artefact is not reproducible without controlling `SOURCE_DATE_EPOCH`, the compiler and the build
  path. Until that is done, md5 differences between builds mean nothing and only BuildID *presence*
  is informative.
- **No frame-time baseline.** PBZ is the only title measured, by eye and by the overlay's fps.
- **No power or CPU baseline** beyond the suballocator map churn above; the overlay's `PWR` rail is
  not a usable signal (see `HANDOFF.md`).

## Device privileges

The Odin 3's stock firmware runs `PServerBinder` as uid 0 in `u:r:pservice:s0`. Transaction 0 takes a
`String[] {command, mode}` and executes the command as root; it is the channel ClusterTune, PULSE and
Odin Hub use for sysfs. Reached here with a small `app_process` class and a `Parcel`, it makes the
kernel side of this port inspectable: `/vendor/firmware/gen80000_aqe.fw`, the unstripped
`msm_kgsl.ko`, the kgsl debugfs tree and the GPU snapshot dump are all readable.

That does **not** make P6 solvable — the AQE is armed by the kernel and its descriptor is a GMU
buffer no driver writes — but it does mean "we cannot see it" is no longer the reason.
