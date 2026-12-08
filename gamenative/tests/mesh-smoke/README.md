# mesh-smoke

Does a `VK_EXT_mesh_shader` pipeline actually draw? This is the only thing that
can answer that on our devices: no installed title can reach the path, because
`vkd3d-proton` reports `D3D12_MESH_SHADER_TIER_1` only when *both* `meshShader`
and `taskShader` are advertised (`libs/vkd3d/device.c:9147`), and we advertise
only the former — plus the containers set `VKD3D_SHADER_MODEL=6_0`, and D3D12
mesh shaders need 6.5.

## Build and run

```sh
./build.sh                                   # needs NDK r29 + glslangValidator
adb push mesh_smoke /data/local/tmp/
adb push build-v27-android/src/freedreno/vulkan/libvulkan_freedreno.so \
         /data/local/tmp/turnip/mesh.so      # must be UNSTRIPPED (.symtab)
adb shell 'cd /data/local/tmp && TU_MESH=1 ./mesh_smoke /data/local/tmp/turnip/mesh.so'
```

The driver is loaded by hand: turnip exports nothing through `.dynsym` (one
object, `HMI`), so the Vulkan loader cannot `dlopen` it. The test resolves
`vk_icdGetInstanceProcAddr` from `.symtab` plus the load bias and calls through
it. `TU_MESH` must be set, or the extension is not advertised at all.

## What it does

64x64 RGBA8 image, clear to black, one mesh workgroup emitting a full-viewport
triangle, fragment shader writes opaque green, centre pixel read back.

| result | meaning |
|---|---|
| `MESH-OK` | created, dispatched, rasterised — P6 works end to end |
| `MESH-NO-OUTPUT` | pipeline fine, the dispatch produced nothing (AQE packet or program state) |
| `MESH-WRONG-COLOUR` | the draw ran but the colour path is wrong |
| `PIPELINE-FAILED` | mesh path broken at creation |
| `NO-MESH-EXTENSION` | `TU_MESH` was not set |

Two more modes: `--task` / `--task-noemit` put a task stage in front (see
`task.task` / `task_noemit.task`), and `--exts` prints the device's raw extension
list and exits — that is what made the vendor's own feature set diffable
(`BASELINE.md` §"What the vendor actually advertises").

The instance is created with `VK_EXT_debug_utils` and a messenger, because
`MESA_DEBUG=0` with no messenger makes `__vk_log_impl` return before printing —
without it a `VK_ERROR_*` from inside the driver arrives with no explanation.

## First results (Odin 3, Adreno 830, mesa 36c6fee3dc2 + fixes)

Three null dereferences in the driver, all from the pipeline having no VS:

| site | fault |
|---|---|
| `tu6_emit_vpc()` | `last_shader = vs` (NULL) → `->stream_output`, fault @0x694 |
| `tu6_patch_control_points()` | `tcs->variant` with no tessellation, fault @0x28 |
| `tu6_const_size()` | `shaders[VERTEX]->const_state`, fault @0x178 |

Fixed in `2b7aaec547b`. After that: pipeline creation succeeds, the draw is
submitted, and the GPU reports

```
kgsl: GPU PAGE FAULT: addr = 0 ... FAULTING BLOCK: CP (read translation fault)
gmu:  CP | Protected mode error | WRITE | addr=0x0ab1f
```

— the CP dereferencing a null address the AQE dispatch packet gave it, which is
the packet's undecoded `sink_addr`/`flags`/`region_size` fields being emitted as
zero (`docs/port-rutabaga-v27/HANDOFF.md`, "What the device is expected to
settle" items 1–2). So the next step is decoding those three fields, not
debugging this test.
