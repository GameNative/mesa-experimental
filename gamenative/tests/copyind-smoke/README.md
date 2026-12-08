# Copy-memory-indirect smoke test

Validates `VK_KHR_copy_memory_indirect`. Four indirect copies described by a command buffer are
issued into a poisoned destination, and every byte is compared.

```
RESULT: COPYINDIRECT-OK  4 indirect copies are byte-exact
```

## It is not reachable from an app on this platform

Measured: the driver's extension table sets `KHR_copy_memory_indirect = true`, but the runtime's
`vk_android_allowed_device_extensions` table requires `ANDROID_API_LEVEL >= 37` and this build is
API 36, so `vkEnumerateDeviceExtensionProperties` filters it out and `vkCreateDevice` rejects the
name with `VK_ERROR_EXTENSION_NOT_PRESENT`. Nothing an app does can reach the code.

That is mesa policy, not a defect here, and it means the extension is neither a risk to users nor a
parity gap — the vendor driver does not advertise it either. The test therefore uses a temporary
build that skips the allow-list, purely to prove the implementation is correct.

## Running it

```sh
./build.sh
adb push copyind_smoke /data/local/tmp/
adb push <unstripped libvulkan_freedreno.so> /data/local/tmp/turnip/x.so
adb shell 'cd /data/local/tmp && ./copyind_smoke /data/local/tmp/turnip/x.so'
```

Against a stock build it prints `RESULT: NO-EXTENSION`, which is the expected answer and not a
failure of the driver.

| variable | meaning |
|---|---|
| `VK_INDIRECT_COUNT` | number of copies to issue (default 4, max 8) |
| `VK_INDIRECT_STRIDE` | command stride in bytes (default `sizeof(command)` = 24) |

Measured on the Odin 3: count 1, 4 and 8, and strides 24, 32 and 64 all byte-exact, with the bytes
outside the described ranges left untouched.

The driver must be **unstripped** (`llvm-strip --strip-debug`, never `--strip-all`): like the other
harnesses this one resolves `vk_icdGetInstanceProcAddr` through `.symtab`.

## Note on the struct layouts

The command and info structs are spelled out here from `include/vulkan/vulkan_core.h`, not taken
from the Android NDK headers. The NDK predates the extension and carries only the `NV` variant, so
building against it produced a struct with the right name and the wrong shape — which compiles, and
then sends the driver a copy count read out of the wrong field.
