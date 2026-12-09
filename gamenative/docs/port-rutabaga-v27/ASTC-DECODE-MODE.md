# VK_EXT_astc_decode_mode on A8XX

Status: **implemented and advertised on A8XX (chip >= 8)**, which is the Odin 3's
Adreno 830.  Not advertised on a6xx/a7xx, matching the reference driver.

## Hardware

There is no decode-mode field in the a6xx/a7xx `TEX_MEMOBJ` descriptor.  A8XX
adds two bits to dword 5 (the dword carrying `FLAG_HI` / `MUTABLEEN`):

| bit | name | selects |
|---|---|---|
| 26 | `ASTC_DECODE_RGB9E5` | decode to `VK_FORMAT_E5B9G9R9_UFLOAT_PACK32` |
| 28 | `ASTC_DECODE_UNORM8` | decode to `VK_FORMAT_R8G8B8A8_UNORM` |
| both 0 | default | FP16 decode, or the fixed narrow decode of an sRGB format |

sRGB is not a decode-mode value: the existing `A8XX_TEX_MEMOBJ_4_SRGB` bit
(dword 4 bit 5) is still set from the view format, and an sRGB ASTC view
ignores `VkImageViewASTCDecodeModeEXT` as the spec requires.

The bit positions are not documented in Mesa's register DB; they were read out
of the reference driver (below) and are now named in
`src/freedreno/registers/adreno/a8xx_descriptors.xml`.

## Evidence from the reference binary

`Turnip-Rutabaga-v3/libvulkan_freedreno.so` (GameHub, Mesa 26.3.0-devel
`b00479181d`, unstripped, A8XX):

- `tu_image_view_init` walks `pCreateInfo->pNext` for sType
  `0x3b9bcfb8` (`VK_STRUCTURE_TYPE_IMAGE_VIEW_ASTC_DECODE_MODE_EXT`) and reads
  `decodeMode` at struct offset 0x10.  It maps
  `VK_FORMAT_E5B9G9R9_UFLOAT_PACK32` (123) to 1 and
  `VK_FORMAT_R8G8B8A8_UNORM` (37) to 2, but only when the chip byte is >= 8
  (`cmp w8,#8; b.lo`).
- `fdl6_view_init<(chip)8>` loads that argument (its `fdl_view_args` offset
  0x30) and ORs bit 26 of descriptor dword 5 for mode 1, bit 28 for mode 2
  (`mov w9,#0x4000000` / `mov w9,#0x10000000`; store to view+0x40, which is
  `descriptor[5]` at struct offset 0x2c + 5*4).  The same dword also carries
  `MUTABLEEN` (bit 31).
- `fdl6_view_init<(chip)6>` and `<(chip)7>` contain no read of that argument
  and no such bits.
- The device extension table entry has index 133
  (`VK_EXT_astc_decode_mode` in `vk_device_extensions`) and is written as
  `chip > 7` (`cmp w26,#7; cset w7,hi; strb w7,[x19,#0xdd]`, table base
  `x19+0x58` in `vk_common_EnumerateDeviceExtensionProperties`).
  This is why the reference advertises the extension on the Adreno 830/840
  but not on a740 and older.

## API gate

`VK_EXT_astc_decode_mode` is **not** gated by
`vk_android_allowed_device_extensions`.  `c_android_condition()` returns
`true` for anything not starting with `VK_KHX`/`VK_KHR`/`VK_GOOGLE`/
`VK_ANDROID` (`src/vulkan/util/vk_extensions.py:106-109`), and `VK_EXT` is not
one of `ANDROID_EXTENSION_WHITELIST_PREFIXES`
(`src/vulkan/util/vk_extensions.py:414-419`).  Generated output confirms
`.EXT_astc_decode_mode = true` for every `ANDROID_API_LEVEL`.
(The `VK_KHR_copy_memory_indirect` precedent does not apply: it is `VK_KHR`.)

## Format feature flags / feature struct

There are none to expose.  The extension adds only
`VkImageViewASTCDecodeModeEXT` and `VkPhysicalDeviceASTCDecodeFeaturesEXT`;
the current registry has no `VK_FORMAT_FEATURE_2_ASTC*` enums, and the
`astcDecodeMode` boolean was removed from the feature struct.  The only
feature member is `decodeModeSharedExponent`, set true on A8XX because the
hardware's bit 26 supports RGB9E5.

## Code

- `tu_device.cc`: advertise the extension and `decodeModeSharedExponent`
  when `chip >= A8XX`.
- `tu_image.cc`: read `VkImageViewASTCDecodeModeEXT`; apply it only to
  non-sRGB ASTC views, and reject UNORM8 on ASTC HDR views.
- `freedreno_layout.h` / `fd6_view.cc` / `a8xx_descriptors.xml`: carry the
  decode mode into `TEX_MEMOBJ_5` for A8XX.
