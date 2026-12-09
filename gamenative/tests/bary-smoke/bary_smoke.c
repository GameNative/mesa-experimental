/*
 * bary-smoke - are the fragment barycentric coordinates numerically right?
 *
 * P4 is the last vendor parity gap: the reference driver ships
 * VK_KHR_fragment_shader_barycentric and this tree does not.  The lowering is
 * the interesting part - gl_BaryCoordEXT has no hardware generator on Adreno,
 * so it becomes the (i, j, 1 - i - j) triple of the interpolator's own
 * coordinate space - and a wrong assumption there produces plausible-looking
 * colours rather than a crash.
 *
 * So: draw one triangle whose vertices the C side also knows, have the shader
 * write the weights as colour, read the image back and compare every pixel
 * against the analytic value.  Both variants are exercised, perspective and
 * affine; the geometry submitted has w == 1 on every vertex, so the two must
 * agree with each other and with the reference.  That makes an accidental
 * perspective correction as visible as a missing one.
 *
 * Two further modes cover the interpolation locations that cost nothing to
 * get wrong until something draws an edge:
 *   BARY_CENTROID=1  centroid-qualified input + interpolateAtCentroid against
 *                    the CPU value at the pixel centre, and the guarantee
 *                    that a centroid on a partially covered pixel stays
 *                    inside the triangle.
 *   BARY_SAMPLE=1    sample-qualified input + interpolateAtSample(gl_SampleID)
 *                    into a 4x (or 2x) multisampled target, compared sample
 *                    by sample against the standard sample positions.
 * Both read the multisampled image sample by sample: it cannot be copied to a
 * buffer, and a resolve would average away the very values under test.
 *
 * Run with TU_BARYCENTRIC=1, or the extension is not advertised:
 *   TU_BARYCENTRIC=1 ./bary_smoke /data/local/tmp/turnip/libvulkan_freedreno.so
 *   TU_BARYCENTRIC=1 BARY_PERSP=0 ./bary_smoke <driver.so>
 *   TU_BARYCENTRIC=1 BARY_CENTROID=1 ./bary_smoke <driver.so>
 *   TU_BARYCENTRIC=1 BARY_SAMPLE=1 ./bary_smoke <driver.so>
 *
 * Entry points are resolved from .symtab plus the dlopen load bias: turnip
 * exports nothing usable through .dynsym, so the Vulkan loader cannot open it.
 * Same approach as ../mesh-smoke and ../cm-smoke.
 */
#define _GNU_SOURCE
#include <vulkan/vulkan.h>
#include <dlfcn.h>
#include <elf.h>
#include <link.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <math.h>

#include "bary_spv.h"

#define W 64
#define H 64
#define MAX_SAMPLES 4

typedef PFN_vkVoidFunction (*PFN_GIPA)(VkInstance, const char *);
typedef PFN_vkVoidFunction (*PFN_GDPA)(VkDevice, const char *);

static unsigned char *file_bytes;
static uintptr_t load_bias;
static const char *want_path;

static int fails;
#define CHECK(cond, fmt, ...)                                                  \
   do {                                                                       \
      if (cond) {                                                             \
         printf("  ok    " fmt "\n", ##__VA_ARGS__);                          \
      } else {                                                                \
         printf("  FAIL  " fmt "\n", ##__VA_ARGS__);                          \
         fails++;                                                             \
      }                                                                       \
   } while (0)

static int
phdr_cb(struct dl_phdr_info *info, size_t size, void *data)
{
   (void) size;
   (void) data;
   if (info->dlpi_name && strcmp(info->dlpi_name, want_path) == 0) {
      load_bias = info->dlpi_addr;
      return 1;
   }
   return 0;
}

/* .symtab survives --strip-debug but not --strip-all. */
static void *
sym_lookup(const char *name)
{
   Elf64_Ehdr *eh = (Elf64_Ehdr *) file_bytes;
   if (memcmp(eh->e_ident, ELFMAG, SELFMAG) != 0)
      return NULL;

   Elf64_Shdr *sh = (Elf64_Shdr *) (file_bytes + eh->e_shoff);
   for (unsigned i = 0; i < eh->e_shnum; i++) {
      if (sh[i].sh_type != SHT_SYMTAB)
         continue;
      Elf64_Shdr *strh = &sh[sh[i].sh_link];
      Elf64_Sym *syms = (Elf64_Sym *) (file_bytes + sh[i].sh_offset);
      unsigned count = sh[i].sh_size / sizeof(Elf64_Sym);
      for (unsigned j = 0; j < count; j++) {
         if (!syms[j].st_name || (syms[j].st_info & 0xf) != STT_FUNC)
            continue;
         const char *n =
            (const char *) file_bytes + strh->sh_offset + syms[j].st_name;
         if (strcmp(n, name) == 0)
            return (void *) (load_bias + syms[j].st_value);
      }
   }
   return NULL;
}

static PFN_GIPA gipa;
static PFN_GDPA gdpa;

#define D(name) ({                                                             \
   void *p = gdpa ? gdpa(dev, #name) : NULL;                                    \
   if (!p && gipa)                                                             \
      p = gipa(inst, #name);                                                   \
   p;                                                                          \
})

static VkInstance inst;
static VkPhysicalDevice phys;
static VkDevice dev;

static int
has_extension(const VkExtensionProperties *props, uint32_t count,
              const char *name)
{
   for (uint32_t i = 0; i < count; i++)
      if (strcmp(props[i].extensionName, name) == 0)
         return 1;
   return 0;
}

static VKAPI_ATTR VkBool32 VKAPI_CALL
debug_cb(VkDebugUtilsMessageSeverityFlagBitsEXT sev,
         VkDebugUtilsMessageTypeFlagsEXT type,
         const VkDebugUtilsMessengerCallbackDataEXT *data, void *ud)
{
   (void) sev;
   (void) type;
   (void) ud;
   printf("  [driver] %s\n", data->pMessage);
   return VK_FALSE;
}

/* Barycentric weights of point p with respect to the triangle (a, b, c), in the
 * order the vertices were submitted.  Standard signed-area form; the geometry
 * here is non-degenerate by construction.
 */
static void
barycentric(const double *a, const double *b, const double *c, double px,
            double py, double out[3])
{
   const double d = (b[0] - a[0]) * (c[1] - a[1]) -
                    (c[0] - a[0]) * (b[1] - a[1]);

   const double wa = ((b[0] - px) * (c[1] - py) -
                      (c[0] - px) * (b[1] - py)) / d;
   const double wb = ((c[0] - px) * (a[1] - py) -
                      (a[0] - px) * (c[1] - py)) / d;
   out[0] = wa;
   out[1] = wb;
   out[2] = 1.0 - wa - wb;
}

static unsigned
sample_count_to_uint(VkSampleCountFlagBits samples)
{
   switch (samples) {
   case VK_SAMPLE_COUNT_2_BIT:
      return 2;
   case VK_SAMPLE_COUNT_4_BIT:
      return 4;
   default:
      return 1;
   }
}

/* Vulkan's standard sample locations (the "Standard Sample Locations" table),
 * (x, y) relative to the upper-left corner of the pixel.  The device reports
 * standardSampleLocations = true, and the harness checks that, because the
 * reference is only defensible if these are the positions the rasteriser uses.
 * vkGetPhysicalDeviceMultisamplePropertiesEXT does not return them -- it only
 * reports the custom-location grid size -- so they are spelled out here.
 */
static const float
standard_sample_pos[2][MAX_SAMPLES][2] = {
   /* 2x */
   { { 0.75f, 0.75f }, { 0.25f, 0.25f } },
   /* 4x */
   {
      { 0.375f, 0.125f },
      { 0.875f, 0.375f },
      { 0.125f, 0.625f },
      { 0.625f, 0.875f },
   },
};

/* The expanded read-back lays out one output pixel per (pixel, sample), so a
 * row is W * nsamples pixels wide and row 0 is still NDC y = -1. */
static const float *
expanded_pixel(const void *mapped, int y, int x, unsigned s, unsigned nsamples)
{
   return (const float *) ((const char *) mapped +
                           (((size_t) y * W * nsamples) +
                            (size_t) x * nsamples + s) * 16);
}


int
main(int argc, char **argv)
{
   setvbuf(stdout, NULL, _IONBF, 0);

   const char *drv =
      argc > 1 ? argv[1] : "/data/local/tmp/turnip/libvulkan_freedreno.so";
   want_path = drv;

   const int persp = getenv("BARY_PERSP") != NULL ? atoi(getenv("BARY_PERSP")) : 1;
   const int control = getenv("BARY_CONST") != NULL;
   const int pervertex = getenv("BARY_PERVERTEX") != NULL;
   const int centroid = getenv("BARY_CENTROID") != NULL;
   const int sample_mode = getenv("BARY_SAMPLE") != NULL;
   const int ms_mode = centroid || sample_mode;

   if (control + pervertex + centroid + sample_mode > 1) {
      printf("choose one of BARY_CONST, BARY_PERVERTEX, BARY_CENTROID, "
             "BARY_SAMPLE\n");
      return 2;
   }

   printf("bary_smoke: %s  [%dx%d, %s]\n", drv, W, H,
          control       ? "control: constant colour"
          : pervertex   ? "per-vertex input"
          : centroid    ? "centroid input + interpolateAtCentroid"
          : sample_mode ? "sample input + interpolateAtSample(gl_SampleID)"
                        : (persp ? "perspective weights" : "affine weights"));

   void *h = dlopen(drv, RTLD_NOW | RTLD_LOCAL);
   if (!h) {
      printf("dlopen failed: %s\n", dlerror());
      return 2;
   }

   FILE *f = fopen(drv, "rb");
   if (!f) {
      printf("cannot read %s\n", drv);
      return 2;
   }
   fseek(f, 0, SEEK_END);
   long fsize = ftell(f);
   fseek(f, 0, SEEK_SET);
   file_bytes = malloc(fsize);
   if (fread(file_bytes, 1, fsize, f) != (size_t) fsize) {
      printf("short read\n");
      return 2;
   }
   fclose(f);

   dl_iterate_phdr(phdr_cb, NULL);
   if (!load_bias) {
      printf("driver not found in the link map\n");
      return 2;
   }

   gipa = (PFN_GIPA) sym_lookup("vk_icdGetInstanceProcAddr");
   gdpa = (PFN_GDPA) sym_lookup("vkGetDeviceProcAddr");
   if (!gipa) {
      printf("no vk_icdGetInstanceProcAddr in .symtab (stripped with "
             "--strip-all?)\n");
      return 2;
   }

   /* ------------------------------------------------------------- instance */
   PFN_vkCreateInstance create_instance =
      (PFN_vkCreateInstance) gipa(NULL, "vkCreateInstance");
   PFN_vkEnumerateInstanceExtensionProperties enum_inst_ext =
      (PFN_vkEnumerateInstanceExtensionProperties)
         gipa(NULL, "vkEnumerateInstanceExtensionProperties");

   uint32_t n = 0;
   enum_inst_ext(NULL, &n, NULL);
   VkExtensionProperties *exts = calloc(n, sizeof(*exts));
   enum_inst_ext(NULL, &n, exts);

   const char *inst_exts[2];
   uint32_t n_inst_exts = 0;
   if (has_extension(exts, n, "VK_EXT_debug_utils"))
      inst_exts[n_inst_exts++] = "VK_EXT_debug_utils";

   VkApplicationInfo app = {
      .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
      .apiVersion = VK_API_VERSION_1_3,
   };
   VkInstanceCreateInfo ici = {
      .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
      .pApplicationInfo = &app,
      .enabledExtensionCount = n_inst_exts,
      .ppEnabledExtensionNames = inst_exts,
   };
   VkResult r = create_instance(&ici, NULL, &inst);
   CHECK(r == VK_SUCCESS, "vkCreateInstance -> %d", r);
   if (r != VK_SUCCESS)
      return 1;

   PFN_vkCreateDebugUtilsMessengerEXT create_dbg =
      (PFN_vkCreateDebugUtilsMessengerEXT)
         gipa(inst, "vkCreateDebugUtilsMessengerEXT");
   if (create_dbg) {
      VkDebugUtilsMessengerCreateInfoEXT dci = {
         .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT,
         .messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT |
                            VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT,
         .messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                        VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT,
         .pfnUserCallback = debug_cb,
      };
      VkDebugUtilsMessengerEXT m;
      create_dbg(inst, &dci, NULL, &m);
   }

   /* ------------------------------------------------------------- physical */
   PFN_vkEnumeratePhysicalDevices enum_phys =
      (PFN_vkEnumeratePhysicalDevices) gipa(inst, "vkEnumeratePhysicalDevices");
   uint32_t np = 0;
   enum_phys(inst, &np, NULL);
   if (np == 0) {
      printf("no physical devices\n");
      return 1;
   }
   VkPhysicalDevice *physv = calloc(np, sizeof(*physv));
   enum_phys(inst, &np, physv);
   phys = physv[0];

   PFN_vkGetPhysicalDeviceProperties get_props =
      (PFN_vkGetPhysicalDeviceProperties)
         gipa(inst, "vkGetPhysicalDeviceProperties");
   PFN_vkEnumerateDeviceExtensionProperties enum_dev_ext =
      (PFN_vkEnumerateDeviceExtensionProperties)
         gipa(inst, "vkEnumerateDeviceExtensionProperties");

   VkPhysicalDeviceProperties props;
   get_props(phys, &props);
   printf("device: %s  api %u.%u.%u\n", props.deviceName,
          VK_VERSION_MAJOR(props.apiVersion),
          VK_VERSION_MINOR(props.apiVersion),
          VK_VERSION_PATCH(props.apiVersion));

   uint32_t nd = 0;
   enum_dev_ext(phys, NULL, &nd, NULL);
   VkExtensionProperties *dexts = calloc(nd, sizeof(*dexts));
   enum_dev_ext(phys, NULL, &nd, dexts);

   const int have_bary = has_extension(
      dexts, nd, "VK_KHR_fragment_shader_barycentric");
   CHECK(have_bary, "VK_KHR_fragment_shader_barycentric advertised "
         "(%u extensions total)", nd);
   if (!have_bary) {
      printf("\nRESULT: NO-BARYCENTRIC-EXTENSION  (set TU_BARYCENTRIC=1)\n");
      return 1;
   }

   /* ------------------------------------------------------ multisample setup */
   /* The centroid and sample modes render into a real multisampled colour
    * target.  RGBA32F is renderable at 4x on this class of hardware; ask the
    * format rather than assume, and fall back to 2x, whose standard sample
    * positions have the same centroid (0.5, 0.5).
    */
   VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
   unsigned nsamples = 1;
   if (ms_mode) {
      PFN_vkGetPhysicalDeviceImageFormatProperties get_img_fmt =
         (PFN_vkGetPhysicalDeviceImageFormatProperties)
            gipa(inst, "vkGetPhysicalDeviceImageFormatProperties");
      const VkSampleCountFlagBits cands[] = {
         VK_SAMPLE_COUNT_4_BIT, VK_SAMPLE_COUNT_2_BIT,
      };
      for (unsigned i = 0; i < 2; i++) {
         VkImageFormatProperties ifp;
         r = get_img_fmt(phys, VK_FORMAT_R32G32B32A32_SFLOAT,
                         VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
                         VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                            VK_IMAGE_USAGE_SAMPLED_BIT,
                         0, &ifp);
         if (r == VK_SUCCESS && (ifp.sampleCounts & cands[i])) {
            samples = cands[i];
            break;
         }
      }
      CHECK(samples != VK_SAMPLE_COUNT_1_BIT,
            "multisampled RGBA32F colour target (4x or 2x)");
      CHECK(props.limits.standardSampleLocations,
            "standard sample locations (the CPU reference needs them)");
      if (samples == VK_SAMPLE_COUNT_1_BIT ||
          !props.limits.standardSampleLocations) {
         printf("\nRESULT: MSAA-UNSUPPORTED  no standard-location "
                "multisampled RGBA32F target\n");
         return 1;
      }
      nsamples = sample_count_to_uint(samples);

      /* Informational: the extension reports the custom sample-location grid
       * size, not the positions.  The positions used by the reference are the
       * Vulkan standard ones above, which standardSampleLocations guarantees.
       */
      PFN_vkGetPhysicalDeviceMultisamplePropertiesEXT get_ms_props =
         (PFN_vkGetPhysicalDeviceMultisamplePropertiesEXT)
            gipa(inst, "vkGetPhysicalDeviceMultisamplePropertiesEXT");
      if (get_ms_props) {
         VkMultisamplePropertiesEXT msp = {
            .sType = VK_STRUCTURE_TYPE_MULTISAMPLE_PROPERTIES_EXT,
         };
         get_ms_props(phys, samples, &msp);
         printf("multisample: %ux, sample location grid %ux%u\n", nsamples,
                msp.maxSampleLocationGridSize.width,
                msp.maxSampleLocationGridSize.height);
      } else {
         printf("multisample: %ux, vkGetPhysicalDeviceMultisamplePropertiesEXT "
                "unavailable\n", nsamples);
      }
   }

   /* --------------------------------------------------------------- device */
   PFN_vkGetPhysicalDeviceFeatures get_feats =
      (PFN_vkGetPhysicalDeviceFeatures) gipa(inst, "vkGetPhysicalDeviceFeatures");
   VkPhysicalDeviceFeatures feats = { 0 };
   get_feats(phys, &feats);
   if (sample_mode) {
      CHECK(feats.sampleRateShading, "sampleRateShading (gl_SampleID)");
      if (!feats.sampleRateShading) {
         printf("\nRESULT: SAMPLE-ID-UNSUPPORTED  sampleRateShading is false\n");
         return 1;
      }
   }

   PFN_vkGetPhysicalDeviceQueueFamilyProperties get_qf =
      (PFN_vkGetPhysicalDeviceQueueFamilyProperties)
         gipa(inst, "vkGetPhysicalDeviceQueueFamilyProperties");
   uint32_t nqf = 0;
   get_qf(phys, &nqf, NULL);
   VkQueueFamilyProperties *qfs = calloc(nqf, sizeof(*qfs));
   get_qf(phys, &nqf, qfs);

   uint32_t qfam = UINT32_MAX;
   for (uint32_t i = 0; i < nqf; i++) {
      if (qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
         qfam = i;
         break;
      }
   }
   CHECK(qfam != UINT32_MAX, "graphics queue family found");

   const float prio = 1.0f;
   VkDeviceQueueCreateInfo qci = {
      .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
      .queueFamilyIndex = qfam,
      .queueCount = 1,
      .pQueuePriorities = &prio,
   };
   VkPhysicalDeviceFragmentShaderBarycentricFeaturesKHR bary_feat = {
      .sType =
         VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_BARYCENTRIC_FEATURES_KHR,
      .fragmentShaderBarycentric = VK_TRUE,
   };
   /* gl_SampleID is only valid with sampleRateShading enabled.  Enable it when
    * the device has it (the sample mode checked above that it does); the other
    * modes neither read gl_SampleID nor turn on sample shading.
    */
   VkPhysicalDeviceFeatures enabled_feats = { 0 };
   enabled_feats.sampleRateShading = feats.sampleRateShading;
   const char *dev_exts[] = { "VK_KHR_fragment_shader_barycentric" };
   VkDeviceCreateInfo dci = {
      .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .pNext = &bary_feat,
      .queueCreateInfoCount = 1,
      .pQueueCreateInfos = &qci,
      .pEnabledFeatures = &enabled_feats,
      .enabledExtensionCount = 1,
      .ppEnabledExtensionNames = dev_exts,
   };
   PFN_vkCreateDevice create_device =
      (PFN_vkCreateDevice) gipa(inst, "vkCreateDevice");
   r = create_device(phys, &dci, NULL, &dev);
   CHECK(r == VK_SUCCESS, "vkCreateDevice with fragmentShaderBarycentric "
         "(-> %d)", r);

   PFN_vkGetDeviceQueue get_queue =
      (PFN_vkGetDeviceQueue) D(vkGetDeviceQueue);
   VkQueue queue;
   get_queue(dev, qfam, 0, &queue);

   /* ---------------------------------------------------------------- image */
   PFN_vkCreateImage create_image = (PFN_vkCreateImage) D(vkCreateImage);
   PFN_vkGetImageMemoryRequirements get_img_req =
      (PFN_vkGetImageMemoryRequirements) D(vkGetImageMemoryRequirements);
   PFN_vkAllocateMemory alloc_mem = (PFN_vkAllocateMemory) D(vkAllocateMemory);
   PFN_vkBindImageMemory bind_img = (PFN_vkBindImageMemory) D(vkBindImageMemory);
   PFN_vkMapMemory map_mem = (PFN_vkMapMemory) D(vkMapMemory);
   PFN_vkInvalidateMappedMemoryRanges invalidate =
      (PFN_vkInvalidateMappedMemoryRanges) D(vkInvalidateMappedMemoryRanges);

   /* The colour target is an ordinary optimal-tiled image and the result is
    * copied into a host-visible buffer.  Rendering straight into a linear image
    * is legal in theory and cost an afternoon in practice: the read-back
    * disagreed with the rasteriser at the triangle's edges, which says nothing
    * about barycentric coordinates.  This path has no such question in it.
    */
   VkImageCreateInfo img_ci = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
      .imageType = VK_IMAGE_TYPE_2D,
      .format = VK_FORMAT_R32G32B32A32_SFLOAT,
      .extent = { W, H, 1 },
      .mipLevels = 1,
      .arrayLayers = 1,
      .samples = samples,
      .tiling = VK_IMAGE_TILING_OPTIMAL,
      /* The plain modes copy this image out directly.  The MSAA modes cannot:
       * a multisampled image is not a legal copy source, so they sample it in
       * the expansion pass and copy the single-sample expansion instead.
       */
      .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
               (ms_mode ? VK_IMAGE_USAGE_SAMPLED_BIT
                        : VK_IMAGE_USAGE_TRANSFER_SRC_BIT),
      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
   };
   VkImage img;
   r = create_image(dev, &img_ci, NULL, &img);
   CHECK(r == VK_SUCCESS, "vkCreateImage (%dx%d, %ux) -> %d", W, H, nsamples,
         r);

   PFN_vkGetPhysicalDeviceMemoryProperties get_mem_props =
      (PFN_vkGetPhysicalDeviceMemoryProperties)
         gipa(inst, "vkGetPhysicalDeviceMemoryProperties");
   VkPhysicalDeviceMemoryProperties mp;
   get_mem_props(phys, &mp);

   VkMemoryRequirements mr;
   get_img_req(dev, img, &mr);

   uint32_t mt = UINT32_MAX;
   for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
      if (mr.memoryTypeBits & (1u << i)) {
         mt = i;
         break;
      }
   }
   CHECK(mt != UINT32_MAX, "memory type for the image");

   VkMemoryAllocateInfo mai = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = mr.size,
      .memoryTypeIndex = mt,
   };
   VkDeviceMemory mem;
   r = alloc_mem(dev, &mai, NULL, &mem);
   CHECK(r == VK_SUCCESS, "vkAllocateMemory (%llu B) -> %d",
         (unsigned long long) mr.size, r);
   bind_img(dev, img, mem, 0);

   /* --------------------------------------------------------- expand image */
   /* One output pixel per (pixel, sample).  A multisampled image is not a
    * legal vkCmdCopyImageToBuffer source (srcImage must have a sample count of
    * one), and a resolve would only return the average of the samples -- the
    * exact quantity this mode must not lose.  A second pass reads the MSAA
    * image with texelFetch(sampler2DMS) and writes this image instead.
    */
   VkImage exp_img = VK_NULL_HANDLE;
   VkDeviceMemory exp_mem = VK_NULL_HANDLE;
   if (ms_mode) {
      VkImageCreateInfo eci = {
         .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
         .imageType = VK_IMAGE_TYPE_2D,
         .format = VK_FORMAT_R32G32B32A32_SFLOAT,
         .extent = { W * (int32_t) nsamples, H, 1 },
         .mipLevels = 1,
         .arrayLayers = 1,
         .samples = VK_SAMPLE_COUNT_1_BIT,
         .tiling = VK_IMAGE_TILING_OPTIMAL,
         .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                  VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
         .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
      };
      r = create_image(dev, &eci, NULL, &exp_img);
      CHECK(r == VK_SUCCESS, "vkCreateImage (expand %dx%d) -> %d",
            W * (int) nsamples, H, r);

      VkMemoryRequirements emr;
      get_img_req(dev, exp_img, &emr);
      uint32_t emt = UINT32_MAX;
      for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
         if (emr.memoryTypeBits & (1u << i)) {
            emt = i;
            break;
         }
      }
      CHECK(emt != UINT32_MAX, "memory type for the expand image");
      VkMemoryAllocateInfo emai = {
         .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
         .allocationSize = emr.size,
         .memoryTypeIndex = emt,
      };
      r = alloc_mem(dev, &emai, NULL, &exp_mem);
      CHECK(r == VK_SUCCESS, "vkAllocateMemory (expand, %llu B) -> %d",
            (unsigned long long) emr.size, r);
      bind_img(dev, exp_img, exp_mem, 0);
   }

   /* Read-back buffer. */
   PFN_vkCreateBuffer create_buf = (PFN_vkCreateBuffer) D(vkCreateBuffer);
   PFN_vkGetBufferMemoryRequirements get_buf_req =
      (PFN_vkGetBufferMemoryRequirements) D(vkGetBufferMemoryRequirements);
   PFN_vkBindBufferMemory bind_buf =
      (PFN_vkBindBufferMemory) D(vkBindBufferMemory);

   const VkDeviceSize buf_size = (VkDeviceSize) W * H * 16 * nsamples;
   VkBufferCreateInfo bci = {
      .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
      .size = buf_size,
      .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
      .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
   };
   VkBuffer rbuf;
   r = create_buf(dev, &bci, NULL, &rbuf);
   CHECK(r == VK_SUCCESS, "vkCreateBuffer (read-back) -> %d", r);

   VkMemoryRequirements bmr;
   get_buf_req(dev, rbuf, &bmr);

   const VkMemoryPropertyFlags host_want =
      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
   uint32_t bmt = UINT32_MAX;
   for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
      if ((bmr.memoryTypeBits & (1u << i)) &&
          (mp.memoryTypes[i].propertyFlags & host_want) == host_want) {
         bmt = i;
         break;
      }
   }
   CHECK(bmt != UINT32_MAX, "host-visible memory type for read-back");
   const bool coherent =
      (mp.memoryTypes[bmt].propertyFlags &
       VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;

   VkMemoryAllocateInfo bmai = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = bmr.size,
      .memoryTypeIndex = bmt,
   };
   VkDeviceMemory bmem;
   r = alloc_mem(dev, &bmai, NULL, &bmem);
   CHECK(r == VK_SUCCESS, "vkAllocateMemory (read-back) -> %d", r);
   bind_buf(dev, rbuf, bmem, 0);

   /* --------------------------------------------------------- render pass */
   PFN_vkCreateRenderPass create_rp =
      (PFN_vkCreateRenderPass) D(vkCreateRenderPass);
   PFN_vkCreateFramebuffer create_fb =
      (PFN_vkCreateFramebuffer) D(vkCreateFramebuffer);

   VkAttachmentDescription att = {
      .format = VK_FORMAT_R32G32B32A32_SFLOAT,
      .samples = samples,
      .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
      .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
      .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
      .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
      .initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
      .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
   };
   VkAttachmentReference ref = {
      .attachment = 0,
      .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
   };
   VkSubpassDescription sub = {
      .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
      .colorAttachmentCount = 1,
      .pColorAttachments = &ref,
   };
   VkRenderPassCreateInfo rp_ci = {
      .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
      .attachmentCount = 1,
      .pAttachments = &att,
      .subpassCount = 1,
      .pSubpasses = &sub,
   };
   VkRenderPass rp;
   r = create_rp(dev, &rp_ci, NULL, &rp);
   CHECK(r == VK_SUCCESS, "vkCreateRenderPass -> %d", r);

   VkImageViewCreateInfo iv_ci = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
      .image = img,
      .viewType = VK_IMAGE_VIEW_TYPE_2D,
      .format = VK_FORMAT_R32G32B32A32_SFLOAT,
      .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
   };
   PFN_vkCreateImageView create_view =
      (PFN_vkCreateImageView) D(vkCreateImageView);
   VkImageView view;
   r = create_view(dev, &iv_ci, NULL, &view);
   CHECK(r == VK_SUCCESS, "vkCreateImageView -> %d", r);

   VkFramebufferCreateInfo fb_ci = {
      .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
      .renderPass = rp,
      .attachmentCount = 1,
      .pAttachments = &view,
      .width = W,
      .height = H,
      .layers = 1,
   };
   VkFramebuffer fb;
   r = create_fb(dev, &fb_ci, NULL, &fb);
   CHECK(r == VK_SUCCESS, "vkCreateFramebuffer -> %d", r);

   /* ------------------------------------------------- expand pass objects */
   VkImageView exp_view = VK_NULL_HANDLE;
   VkRenderPass rp_exp = VK_NULL_HANDLE;
   VkFramebuffer fb_exp = VK_NULL_HANDLE;
   if (ms_mode) {
      VkImageViewCreateInfo ev_ci = {
         .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
         .image = exp_img,
         .viewType = VK_IMAGE_VIEW_TYPE_2D,
         .format = VK_FORMAT_R32G32B32A32_SFLOAT,
         .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
      };
      r = create_view(dev, &ev_ci, NULL, &exp_view);
      CHECK(r == VK_SUCCESS, "vkCreateImageView (expand) -> %d", r);

      VkAttachmentDescription eatt = {
         .format = VK_FORMAT_R32G32B32A32_SFLOAT,
         .samples = VK_SAMPLE_COUNT_1_BIT,
         .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
         .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
         .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
         .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
         .initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
         .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
      };
      VkAttachmentReference eref = {
         .attachment = 0,
         .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
      };
      VkSubpassDescription esub = {
         .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
         .colorAttachmentCount = 1,
         .pColorAttachments = &eref,
      };
      VkRenderPassCreateInfo erp_ci = {
         .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
         .attachmentCount = 1,
         .pAttachments = &eatt,
         .subpassCount = 1,
         .pSubpasses = &esub,
      };
      r = create_rp(dev, &erp_ci, NULL, &rp_exp);
      CHECK(r == VK_SUCCESS, "vkCreateRenderPass (expand) -> %d", r);

      VkFramebufferCreateInfo efb_ci = {
         .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
         .renderPass = rp_exp,
         .attachmentCount = 1,
         .pAttachments = &exp_view,
         .width = W * (uint32_t) nsamples,
         .height = H,
         .layers = 1,
      };
      r = create_fb(dev, &efb_ci, NULL, &fb_exp);
      CHECK(r == VK_SUCCESS, "vkCreateFramebuffer (expand) -> %d", r);
   }

   /* ------------------------------------------------------------- pipeline */
   PFN_vkCreateShaderModule create_sm =
      (PFN_vkCreateShaderModule) D(vkCreateShaderModule);
   PFN_vkCreatePipelineLayout create_pl =
      (PFN_vkCreatePipelineLayout) D(vkCreatePipelineLayout);
   PFN_vkCreateGraphicsPipelines create_gp =
      (PFN_vkCreateGraphicsPipelines) D(vkCreateGraphicsPipelines);

   VkShaderModuleCreateInfo smv = {
      .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
      .codeSize = BARY_VERT_SPV_LEN,
      .pCode = bary_vert_spv,
   };
   VkShaderModule vsm;
   r = create_sm(dev, &smv, NULL, &vsm);
   CHECK(r == VK_SUCCESS, "vkCreateShaderModule(vert) -> %d", r);

   const uint32_t *frag_code =
      control       ? bary_frag_const_spv
      : pervertex   ? bary_frag_pervertex_spv
      : centroid    ? bary_frag_centroid_spv
      : sample_mode ? bary_frag_sample_spv
                    : (persp ? bary_frag_persp_spv : bary_frag_nopersp_spv);
   const uint32_t frag_len =
      control       ? BARY_FRAG_CONST_SPV_LEN
      : pervertex   ? BARY_FRAG_PERVERTEX_SPV_LEN
      : centroid    ? BARY_FRAG_CENTROID_SPV_LEN
      : sample_mode ? BARY_FRAG_SAMPLE_SPV_LEN
                    : (persp ? BARY_FRAG_PERSP_SPV_LEN
                             : BARY_FRAG_NOPERSP_SPV_LEN);

   VkShaderModuleCreateInfo smf = {
      .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
      .codeSize = frag_len,
      .pCode = frag_code,
   };
   VkShaderModule fsm;
   r = create_sm(dev, &smf, NULL, &fsm);
   CHECK(r == VK_SUCCESS, "vkCreateShaderModule(frag, %s) -> %d",
         control       ? "constant"
         : pervertex   ? "PerVertexKHR"
         : centroid    ? "centroid"
         : sample_mode ? "sample"
                       : (persp ? "BaryCoordKHR" : "BaryCoordNoPerspKHR"), r);

   VkPushConstantRange pcr = {
      .stageFlags = VK_SHADER_STAGE_VERTEX_BIT,
      .offset = 0,
      .size = 3 * sizeof(float) * 4,
   };
   VkPipelineLayoutCreateInfo pl_ci = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
      .pushConstantRangeCount = 1,
      .pPushConstantRanges = &pcr,
   };
   VkPipelineLayout pl;
   r = create_pl(dev, &pl_ci, NULL, &pl);
   CHECK(r == VK_SUCCESS, "vkCreatePipelineLayout -> %d", r);

   VkPipelineShaderStageCreateInfo stages[2] = {
      {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
         .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vsm,
         .pName = "main",
      },
      {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
         .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = fsm,
         .pName = "main",
      },
   };
   VkPipelineVertexInputStateCreateInfo vi = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
   };
   VkPipelineInputAssemblyStateCreateInfo ia = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
      .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
   };
   VkViewport vp = { 0, 0, W, H, 0, 1 };
   VkRect2D sc = { { 0, 0 }, { W, H } };
   VkPipelineViewportStateCreateInfo vps = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
      .viewportCount = 1,
      .pViewports = &vp,
      .scissorCount = 1,
      .pScissors = &sc,
   };
   VkPipelineRasterizationStateCreateInfo rs = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
      .polygonMode = VK_POLYGON_MODE_FILL,
      .cullMode = VK_CULL_MODE_NONE,
      .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE,
      .lineWidth = 1.0f,
   };
   VkPipelineMultisampleStateCreateInfo ms = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
      .rasterizationSamples = samples,
      /* Per-sample shading is what makes gl_SampleID meaningful and what
       * stores one invocation in each covered sample slot.  The centroid mode
       * deliberately leaves it off: one invocation per covered pixel, and the
       * centroid input still lands at the centroid.
       */
      .sampleShadingEnable = sample_mode ? VK_TRUE : VK_FALSE,
      .minSampleShading = sample_mode ? 1.0f : 0.0f,
   };
   VkPipelineColorBlendAttachmentState cba = {
      .colorWriteMask = 0xf,
   };
   VkPipelineColorBlendStateCreateInfo cb = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
      .attachmentCount = 1,
      .pAttachments = &cba,
   };
   VkGraphicsPipelineCreateInfo gp_ci = {
      .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
      .stageCount = 2,
      .pStages = stages,
      .pVertexInputState = &vi,
      .pInputAssemblyState = &ia,
      .pViewportState = &vps,
      .pRasterizationState = &rs,
      .pMultisampleState = &ms,
      .pColorBlendState = &cb,
      .layout = pl,
      .renderPass = rp,
   };
   VkPipeline pipe;
   r = create_gp(dev, VK_NULL_HANDLE, 1, &gp_ci, NULL, &pipe);
   CHECK(r == VK_SUCCESS, "vkCreateGraphicsPipelines -> %d", r);
   if (r != VK_SUCCESS) {
      printf("\nRESULT: PIPELINE-FAILED %d\n", r);
      return 1;
   }

   /* ------------------------------------------- expand pipeline (MSAA modes) */
   VkPipeline pipe_exp = VK_NULL_HANDLE;
   VkPipelineLayout pl_exp = VK_NULL_HANDLE;
   VkDescriptorSet dset = VK_NULL_HANDLE;
   if (ms_mode) {
      PFN_vkCreateDescriptorSetLayout create_dsl =
         (PFN_vkCreateDescriptorSetLayout) D(vkCreateDescriptorSetLayout);
      PFN_vkCreateDescriptorPool create_dp =
         (PFN_vkCreateDescriptorPool) D(vkCreateDescriptorPool);
      PFN_vkAllocateDescriptorSets alloc_ds =
         (PFN_vkAllocateDescriptorSets) D(vkAllocateDescriptorSets);
      PFN_vkUpdateDescriptorSets update_ds =
         (PFN_vkUpdateDescriptorSets) D(vkUpdateDescriptorSets);
      PFN_vkCreateSampler create_sampler =
         (PFN_vkCreateSampler) D(vkCreateSampler);

      VkShaderModuleCreateInfo ev_sm = {
         .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
         .codeSize = BARY_EXPAND_VERT_SPV_LEN,
         .pCode = bary_expand_vert_spv,
      };
      VkShaderModule evsm;
      r = create_sm(dev, &ev_sm, NULL, &evsm);
      CHECK(r == VK_SUCCESS, "vkCreateShaderModule(expand vert) -> %d", r);

      /* The expansion shader needs the sample count as a compile-time
       * constant to turn its x coordinate back into (pixel, sample).
       */
      int spec_s = (int) nsamples;
      VkSpecializationMapEntry spec_entry = {
         .constantID = 0,
         .offset = 0,
         .size = sizeof(int),
      };
      VkSpecializationInfo spec = {
         .mapEntryCount = 1,
         .pMapEntries = &spec_entry,
         .dataSize = sizeof(int),
         .pData = &spec_s,
      };
      VkShaderModuleCreateInfo ef_sm = {
         .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
         .codeSize = BARY_EXPAND_FRAG_SPV_LEN,
         .pCode = bary_expand_frag_spv,
      };
      VkShaderModule efsm;
      r = create_sm(dev, &ef_sm, NULL, &efsm);
      CHECK(r == VK_SUCCESS, "vkCreateShaderModule(expand frag) -> %d", r);

      VkPipelineShaderStageCreateInfo estages[2] = {
         {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_VERTEX_BIT,
            .module = evsm,
            .pName = "main",
         },
         {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
            .module = efsm,
            .pName = "main",
            .pSpecializationInfo = &spec,
         },
      };

      VkDescriptorSetLayoutBinding dslb = {
         .binding = 0,
         .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
         .descriptorCount = 1,
         .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
      };
      VkDescriptorSetLayoutCreateInfo dsl_ci = {
         .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
         .bindingCount = 1,
         .pBindings = &dslb,
      };
      VkDescriptorSetLayout dsl;
      r = create_dsl(dev, &dsl_ci, NULL, &dsl);
      CHECK(r == VK_SUCCESS, "vkCreateDescriptorSetLayout -> %d", r);

      VkDescriptorPoolSize dps = {
         .type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
         .descriptorCount = 1,
      };
      VkDescriptorPoolCreateInfo dp_ci = {
         .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
         .maxSets = 1,
         .poolSizeCount = 1,
         .pPoolSizes = &dps,
      };
      VkDescriptorPool dp;
      r = create_dp(dev, &dp_ci, NULL, &dp);
      CHECK(r == VK_SUCCESS, "vkCreateDescriptorPool -> %d", r);

      VkDescriptorSetAllocateInfo dsa = {
         .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
         .descriptorPool = dp,
         .descriptorSetCount = 1,
         .pSetLayouts = &dsl,
      };
      r = alloc_ds(dev, &dsa, &dset);
      CHECK(r == VK_SUCCESS, "vkAllocateDescriptorSets -> %d", r);

      VkSamplerCreateInfo sam_ci = {
         .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
         .magFilter = VK_FILTER_NEAREST,
         .minFilter = VK_FILTER_NEAREST,
         .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
         .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
         .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
         .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
         .maxLod = 0.0f,
      };
      VkSampler sampler;
      r = create_sampler(dev, &sam_ci, NULL, &sampler);
      CHECK(r == VK_SUCCESS, "vkCreateSampler (expand) -> %d", r);

      VkDescriptorImageInfo dii = {
         .sampler = sampler,
         .imageView = view,
         .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
      };
      VkWriteDescriptorSet write = {
         .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
         .dstSet = dset,
         .dstBinding = 0,
         .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
         .pImageInfo = &dii,
      };
      update_ds(dev, 1, &write, 0, NULL);

      VkPipelineLayoutCreateInfo epl_ci = {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
         .setLayoutCount = 1,
         .pSetLayouts = &dsl,
      };
      r = create_pl(dev, &epl_ci, NULL, &pl_exp);
      CHECK(r == VK_SUCCESS, "vkCreatePipelineLayout (expand) -> %d", r);

      VkPipelineVertexInputStateCreateInfo evi = {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
      };
      VkPipelineInputAssemblyStateCreateInfo eia = {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
         .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
      };
      VkViewport evp = { 0, 0, W * (float) nsamples, H, 0, 1 };
      VkRect2D esc = { { 0, 0 }, { W * (uint32_t) nsamples, H } };
      VkPipelineViewportStateCreateInfo evps = {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
         .viewportCount = 1,
         .pViewports = &evp,
         .scissorCount = 1,
         .pScissors = &esc,
      };
      VkPipelineRasterizationStateCreateInfo ers = {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
         .polygonMode = VK_POLYGON_MODE_FILL,
         .cullMode = VK_CULL_MODE_NONE,
         .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE,
         .lineWidth = 1.0f,
      };
      VkPipelineMultisampleStateCreateInfo ems = {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
         .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
      };
      VkPipelineColorBlendStateCreateInfo ecb = {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
         .attachmentCount = 1,
         .pAttachments = &cba,
      };
      VkGraphicsPipelineCreateInfo egp_ci = {
         .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
         .stageCount = 2,
         .pStages = estages,
         .pVertexInputState = &evi,
         .pInputAssemblyState = &eia,
         .pViewportState = &evps,
         .pRasterizationState = &ers,
         .pMultisampleState = &ems,
         .pColorBlendState = &ecb,
         .layout = pl_exp,
         .renderPass = rp_exp,
      };
      r = create_gp(dev, VK_NULL_HANDLE, 1, &egp_ci, NULL, &pipe_exp);
      CHECK(r == VK_SUCCESS, "vkCreateGraphicsPipelines (expand) -> %d", r);
      if (r != VK_SUCCESS) {
         printf("\nRESULT: PIPELINE-FAILED %d  (expand pass)\n", r);
         return 1;
      }
   }

   /* --------------------------------------------------------------- submit */
   PFN_vkCreateCommandPool create_pool =
      (PFN_vkCreateCommandPool) D(vkCreateCommandPool);
   PFN_vkAllocateCommandBuffers alloc_cb =
      (PFN_vkAllocateCommandBuffers) D(vkAllocateCommandBuffers);
   PFN_vkBeginCommandBuffer begin_cb =
      (PFN_vkBeginCommandBuffer) D(vkBeginCommandBuffer);
   PFN_vkEndCommandBuffer end_cb = (PFN_vkEndCommandBuffer) D(vkEndCommandBuffer);
   PFN_vkCmdBeginRenderPass cmd_begin_rp =
      (PFN_vkCmdBeginRenderPass) D(vkCmdBeginRenderPass);
   PFN_vkCmdEndRenderPass cmd_end_rp =
      (PFN_vkCmdEndRenderPass) D(vkCmdEndRenderPass);
   PFN_vkCmdBindPipeline cmd_bind_pipe =
      (PFN_vkCmdBindPipeline) D(vkCmdBindPipeline);
   PFN_vkCmdBindDescriptorSets cmd_bind_ds =
      (PFN_vkCmdBindDescriptorSets) D(vkCmdBindDescriptorSets);
   PFN_vkCmdPushConstants cmd_push =
      (PFN_vkCmdPushConstants) D(vkCmdPushConstants);
   PFN_vkCmdDraw cmd_draw = (PFN_vkCmdDraw) D(vkCmdDraw);
   PFN_vkQueueSubmit queue_submit = (PFN_vkQueueSubmit) D(vkQueueSubmit);
   PFN_vkQueueWaitIdle wait_idle = (PFN_vkQueueWaitIdle) D(vkQueueWaitIdle);

   VkCommandPoolCreateInfo cp_ci = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
      .queueFamilyIndex = qfam,
   };
   VkCommandPool pool;
   create_pool(dev, &cp_ci, NULL, &pool);
   VkCommandBufferAllocateInfo cba_ci = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
      .commandPool = pool,
      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
      .commandBufferCount = 1,
   };
   VkCommandBuffer cmd;
   alloc_cb(dev, &cba_ci, &cmd);

   /* The triangle.  w == 1 on every vertex, so the perspective and affine
    * weights coincide and the two shader variants must agree with each other
    * as well as with the reference.
    */
   const float verts[3][4] = {
      { -0.8f, -0.7f, 0.0f, 1.0f },
      { 0.9f, -0.4f, 0.0f, 1.0f },
      { 0.1f, 0.95f, 0.0f, 1.0f },
   };

   VkCommandBufferBeginInfo cb_ci = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
      .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
   };
   begin_cb(cmd, &cb_ci);

   VkClearValue clear = { .color = { { 0.0f, 0.0f, 0.0f, 0.0f } } };
   VkRenderPassBeginInfo rpb = {
      .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
      .renderPass = rp,
      .framebuffer = fb,
      .renderArea = { { 0, 0 }, { W, H } },
      .clearValueCount = 1,
      .pClearValues = &clear,
   };
   PFN_vkCmdPipelineBarrier cmd_barrier =
      (PFN_vkCmdPipelineBarrier) D(vkCmdPipelineBarrier);
   PFN_vkCmdCopyImageToBuffer cmd_copy =
      (PFN_vkCmdCopyImageToBuffer) D(vkCmdCopyImageToBuffer);

   VkImageMemoryBarrier to_color = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
      .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
      .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .image = img,
      .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
      .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
   };
   cmd_barrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
               VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL, 0,
               NULL, 1, &to_color);

   cmd_begin_rp(cmd, &rpb, VK_SUBPASS_CONTENTS_INLINE);
   cmd_bind_pipe(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
   cmd_push(cmd, pl, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(verts), verts);
   cmd_draw(cmd, 3, 1, 0, 0);
   cmd_end_rp(cmd);

   VkBufferImageCopy bic = {
      .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
      .imageExtent = { W, H, 1 },
   };

   if (!ms_mode) {
      VkImageMemoryBarrier to_src = {
         .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
         .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
         .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
         .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .image = img,
         .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
         .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
         .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
      };
      cmd_barrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                  VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1,
                  &to_src);

      cmd_copy(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rbuf, 1, &bic);
   } else {
      /* The multisampled target is sampled by the expansion pass.  It must
       * change layout between the two passes; the expansion image then leaves
       * colour-attachment layout for the copy.
       */
      VkImageMemoryBarrier ms_read = {
         .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
         .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
         .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
         .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .image = img,
         .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
         .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
         .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
      };
      cmd_barrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                  VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0, NULL,
                  1, &ms_read);

      VkImageMemoryBarrier exp_color = {
         .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
         .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
         .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
         .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .image = exp_img,
         .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
         .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
      };
      cmd_barrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                  VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL,
                  0, NULL, 1, &exp_color);

      VkRenderPassBeginInfo erpb = {
         .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
         .renderPass = rp_exp,
         .framebuffer = fb_exp,
         .renderArea = { { 0, 0 }, { W * (uint32_t) nsamples, H } },
         .clearValueCount = 1,
         .pClearValues = &clear,
      };
      cmd_begin_rp(cmd, &erpb, VK_SUBPASS_CONTENTS_INLINE);
      cmd_bind_pipe(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_exp);
      cmd_bind_ds(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pl_exp, 0, 1, &dset,
                  0, NULL);
      cmd_draw(cmd, 3, 1, 0, 0);
      cmd_end_rp(cmd);

      VkImageMemoryBarrier exp_src = {
         .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
         .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
         .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
         .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .image = exp_img,
         .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
         .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
         .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
      };
      cmd_barrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                  VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1,
                  &exp_src);

      VkBufferImageCopy ebic = {
         .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
         .imageExtent = { W * (uint32_t) nsamples, H, 1 },
      };
      cmd_copy(cmd, exp_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rbuf, 1,
               &ebic);
   }

   end_cb(cmd);

   VkSubmitInfo si = {
      .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
      .commandBufferCount = 1,
      .pCommandBuffers = &cmd,
   };
   r = queue_submit(queue, 1, &si, VK_NULL_HANDLE);
   CHECK(r == VK_SUCCESS, "vkQueueSubmit -> %d", r);
   r = wait_idle(queue);
   CHECK(r == VK_SUCCESS, "vkQueueWaitIdle -> %d", r);

   /* ------------------------------------------------------------ read back */
   void *mapped = NULL;
   r = map_mem(dev, bmem, 0, VK_WHOLE_SIZE, 0, &mapped);
   CHECK(r == VK_SUCCESS, "vkMapMemory -> %d", r);

   if (!coherent) {
      VkMappedMemoryRange mrange = {
         .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
         .memory = bmem,
         .offset = 0,
         .size = VK_WHOLE_SIZE,
      };
      invalidate(dev, 1, &mrange);
   }

   /* --------------------------------------------------------------- compare */
   double a[3] = { verts[0][0], verts[0][1] };
   double b[3] = { verts[1][0], verts[1][1] };
   double c[3] = { verts[2][0], verts[2][1] };

   int covered = 0, bad = 0;
   double worst = 0.0;
   int fby = 0, fbx = 0;
   double fgot[3] = { 0 }, fwant[3] = { 0 };

   if (!ms_mode) {
   for (int y = 0; y < H; y++) {
      for (int x = 0; x < W; x++) {
         const float *px = (const float *) ((const char *) mapped +
                                            (size_t) y * W * 16 + x * 16);

         /* NDC of the pixel centre.  Vulkan's framebuffer row 0 is NDC y = -1,
          * so this is the same sign as x.  (Getting it backwards is worth a
          * note only because it looks like a driver bug: the rendered triangle
          * is simply the mirror of the predicted one, and the control shader
          * below is what tells the two apart.)
          */
         const double nx = 2.0 * (x + 0.5) / W - 1.0;
         const double ny = 2.0 * (y + 0.5) / H - 1.0;

         double want[3];
         barycentric(a, b, c, nx, ny, want);

         /* Only pixels well inside the triangle are compared.  At an edge the
          * hardware's coverage decision is not something a CPU predicate can
          * reproduce exactly - the top-left rule, the pixel-centre tie-break -
          * so those pixels say nothing about the weights.  A tenth of a
          * barycentric unit is far outside any of that.
          */
         if (want[0] < 0.01 || want[1] < 0.01 || want[2] < 0.01)
            continue;

         if (control) {
            want[0] = 0.5;
            want[1] = 0.25;
            want[2] = 0.125;
         } else if (pervertex) {
            /* v[0] is vertex 0's raw attribute, which the vertex shader sets
             * to its own clip position, so the whole triangle is one colour.
             */
            want[0] = verts[0][0];
            want[1] = verts[0][1];
            want[2] = verts[0][2];
         }

         covered++;

         const double err =
            fabs(px[0] - want[0]) > fabs(px[1] - want[1])
               ? fabs(px[0] - want[0])
               : fabs(px[1] - want[1]);
         const double err2 = fabs(px[2] - want[2]);
         const double e = err > err2 ? err : err2;
         if (e > worst)
            worst = e;

         if (e > 2.0 / 255.0) {
            if (bad == 0) {
               fbx = x;
               fby = y;
               for (int i = 0; i < 3; i++) {
                  fgot[i] = px[i];
                  fwant[i] = want[i];
               }
            }
            bad++;
         }
      }
   }

   CHECK(covered > 500, "triangle covers pixels (%d of %d)", covered, W * H);
   printf("  worst |error| %.6f, %d of %d covered pixels wrong\n", worst, bad,
          covered);
   if (bad) {
      printf("  first [%d][%d]: got (%.4f %.4f %.4f) want (%.4f %.4f %.4f)\n",
             fbx, fby, fgot[0], fgot[1], fgot[2], fwant[0], fwant[1],
             fwant[2]);
   }
   CHECK(bad == 0, "every covered pixel matches the CPU reference");

   if (bad == 0 && control) {
      printf("\nRESULT: BARY-CONTROL-OK  the harness renders (%d pixels)\n",
             covered);
      return 0;
   }
   if (bad == 0 && pervertex) {
      printf("\nRESULT: PERVERTEX-OK  v[0] is the raw vertex attribute on all "
             "%d pixels\n", covered);
      return 0;
   }
   if (bad == 0) {
      printf("\nRESULT: BARY-OK  %s weights match on all %d covered pixels\n",
             persp ? "perspective" : "affine", covered);
      return 0;
   }
   printf("\nRESULT: BARY-MISMATCH  %d of %d covered pixels wrong\n", bad,
          covered);
   return 1;
   }

   /* Every covered sample of the MSAA target has been expanded into its own
    * output pixel: output column x * S + s of row y is sample s of pixel x,y.
    * A covered sample holds the weights the shader wrote for it; an uncovered
    * one still holds the clear value (0,0,0,0).
    */

   if (centroid) {
      int covered_px = 0, partial_in = 0, partial_out = 0;
      int bad_px = 0, bad_full = 0, bad_partial = 0;
      double cworst = 0.0;
      int cfbx = 0, cfby = 0, cfbs = 0;
      double cfgot[4] = { 0 }, cfwant[4] = { 0 };

      for (int y = 0; y < H; y++) {
         for (int x = 0; x < W; x++) {
            const double nx = 2.0 * (x + 0.5) / W - 1.0;
            const double ny = 2.0 * (y + 0.5) / H - 1.0;
            double ref[3];
            barycentric(a, b, c, nx, ny, ref);

            /* A pixel whose centre is inside must interpolate at the centre:
             * the centroid of a fully covered pixel is the centre (the
             * standard 2x and 4x patterns are symmetric about it), and a
             * partially covered pixel whose centre is covered is the case
             * the hardware centroid rule is defined around.  A pixel whose
             * centre is outside keeps only the weaker, spec-defined promise:
             * the value must land inside both the pixel and the triangle.
             */
            const bool centre_in = ref[0] >= 0.0 && ref[1] >= 0.0 &&
                                   ref[2] >= 0.0;

            double val[MAX_SAMPLES][4];
            int ncov = 0;
            for (unsigned s = 0; s < nsamples; s++) {
               const float *px = expanded_pixel(mapped, y, x, s, nsamples);
               if (fabs((double) px[0] + px[1] + px[2] - 1.0) < 0.01) {
                  for (int i = 0; i < 4; i++)
                     val[ncov][i] = px[i];
                  ncov++;
               }
            }
            if (ncov == 0)
               continue;

            covered_px++;
            const bool full = ncov == (int) nsamples;
            if (!full) {
               if (centre_in)
                  partial_in++;
               else
                  partial_out++;
            }

            bool pixel_bad = false;
            for (int k = 0; k < ncov; k++) {
               if (full || centre_in) {
                  double e = 0.0;
                  for (int i = 0; i < 3; i++) {
                     const double d = fabs(val[k][i] - ref[i]);
                     if (d > e)
                        e = d;
                  }
                  {
                     const double d = fabs(val[k][3] - ref[0]);
                     if (d > e)
                        e = d;
                  }
                  if (e > cworst)
                     cworst = e;
                  if (e > 2.0 / 255.0) {
                     if (!pixel_bad && bad_px == 0) {
                        cfbx = x;
                        cfby = y;
                        cfbs = k;
                        for (int i = 0; i < 4; i++) {
                           cfgot[i] = val[k][i];
                           cfwant[i] = i < 3 ? ref[i] : ref[0];
                        }
                     }
                     if (full)
                        bad_full++;
                     else
                        bad_partial++;
                     pixel_bad = true;
                  }
               } else {
                  /* Centre outside: the centroid must not extrapolate.  All
                   * three weights have to be non-negative, and the point they
                   * describe has to be inside this pixel.
                   */
                  bool inside = true;
                  for (int i = 0; i < 3; i++)
                     if (val[k][i] < -0.002)
                        inside = false;
                  if (val[k][3] < -0.002)
                     inside = false;

                  const double wx = val[k][0] * a[0] + val[k][1] * b[0] +
                                    val[k][2] * c[0];
                  const double wy = val[k][0] * a[1] + val[k][1] * b[1] +
                                    val[k][2] * c[1];
                  const double fx = (wx + 1.0) * 0.5 * W;
                  const double fy = (wy + 1.0) * 0.5 * H;
                  if (!inside || fx < x - 0.002 || fx > x + 1.002 ||
                      fy < y - 0.002 || fy > y + 1.002) {
                     if (!pixel_bad && bad_px == 0) {
                        cfbx = x;
                        cfby = y;
                        cfbs = k;
                        for (int i = 0; i < 4; i++) {
                           cfgot[i] = val[k][i];
                           cfwant[i] = i < 3 ? ref[i] : ref[0];
                        }
                     }
                     pixel_bad = true;
                  }
               }
            }

            /* One invocation per pixel, so every covered sample carries the
             * same value.  A difference here means the centroid mode was
             * lowered through a per-sample path.
             */
            for (int k = 1; k < ncov; k++) {
               for (int i = 0; i < 4; i++) {
                  if (fabs(val[k][i] - val[0][i]) > 0.002) {
                     if (!pixel_bad && bad_px == 0) {
                        cfbx = x;
                        cfby = y;
                        cfbs = k;
                        for (int j = 0; j < 4; j++) {
                           cfgot[j] = val[k][j];
                           cfwant[j] = val[0][j];
                        }
                     }
                     pixel_bad = true;
                  }
               }
            }

            if (pixel_bad)
               bad_px++;
         }
      }

      CHECK(covered_px > 500, "triangle covers pixels (%d of %d)",
            covered_px, W * H);
      CHECK(partial_in > 0, "partially covered pixel with centre inside (%d)",
            partial_in);
      CHECK(partial_out > 0,
            "partially covered pixel with centre outside (%d)", partial_out);
      printf("  worst |error| %.6f, %d of %d covered pixels wrong "
             "(%d full, %d partial-centre)\n", cworst, bad_px, covered_px,
             bad_full, bad_partial);
      if (bad_px) {
         printf("  first [%d][%d] sample %d: got (%.4f %.4f %.4f %.4f) "
                "want (%.4f %.4f %.4f %.4f)\n", cfbx, cfby, cfbs, cfgot[0],
                cfgot[1], cfgot[2], cfgot[3], cfwant[0], cfwant[1],
                cfwant[2], cfwant[3]);
      }
      CHECK(bad_px == 0, "every covered pixel is the centre reference or "
            "an interior centroid");

      if (bad_px == 0) {
         printf("\nRESULT: BARY-CENTROID-OK  centroid input and "
                "interpolateAtCentroid match (%d pixels, %d partial "
                "centre-in, %d partial centre-out)\n", covered_px,
                partial_in, partial_out);
         return 0;
      }
      printf("\nRESULT: BARY-CENTROID-MISMATCH  %d of %d covered pixels "
             "wrong\n", bad_px, covered_px);
      return 1;
   }

   /* Sample mode. */
   {
      const int si = nsamples == 4 ? 1 : 0;
      int covered_px = 0, covered_samples = 0, skipped = 0;
      int bad_samples = 0;
      double sworst = 0.0;
      int sfbx = 0, sfby = 0, sfbs = 0;
      double sfgot[4] = { 0 }, sfwant[4] = { 0 };

      for (int y = 0; y < H; y++) {
         for (int x = 0; x < W; x++) {
            bool any = false;
            for (unsigned s = 0; s < nsamples; s++) {
               const double sx = standard_sample_pos[si][s][0];
               const double sy = standard_sample_pos[si][s][1];
               const double nx = 2.0 * (x + sx) / W - 1.0;
               const double ny = 2.0 * (y + sy) / H - 1.0;
               double ref[3];
               barycentric(a, b, c, nx, ny, ref);

               const float *px = expanded_pixel(mapped, y, x, s, nsamples);

               /* Near an edge the fill rule decides, and a sample point a
                * thousandth of a unit either way is not a statement about the
                * interpolator.  Compare only samples comfortably inside, and
                * require comfortably outside ones to still be the clear.
                */
               const bool inside = ref[0] >= 0.01 && ref[1] >= 0.01 &&
                                   ref[2] >= 0.01;
               /* Outside means at least one weight is negative; the three sum
                * to one, so they cannot all be negative at once. */
               const bool outside = ref[0] <= -0.01 || ref[1] <= -0.01 ||
                                    ref[2] <= -0.01;

               if (inside) {
                  any = true;
                  covered_samples++;

                  double e = 0.0;
                  for (int i = 0; i < 3; i++) {
                     const double d = fabs(px[i] - ref[i]);
                     if (d > e)
                        e = d;
                  }
                  {
                     const double d = fabs(px[3] - ref[0]);
                     if (d > e)
                        e = d;
                  }
                  if (e > sworst)
                     sworst = e;

                  if (e > 2.0 / 255.0) {
                     if (bad_samples == 0) {
                        sfbx = x;
                        sfby = y;
                        sfbs = s;
                        for (int i = 0; i < 4; i++) {
                           sfgot[i] = px[i];
                           sfwant[i] = i < 3 ? ref[i] : ref[0];
                        }
                     }
                     bad_samples++;
                  }
               } else if (outside) {
                  /* Every sample not covered by the triangle keeps the clear
                   * value, whatever the shader would have written. */
                  if (fabs(px[0]) > 1e-6 || fabs(px[1]) > 1e-6 ||
                      fabs(px[2]) > 1e-6 || fabs(px[3]) > 1e-6) {
                     if (bad_samples == 0) {
                        sfbx = x;
                        sfby = y;
                        sfbs = s;
                        for (int i = 0; i < 4; i++) {
                           sfgot[i] = px[i];
                           sfwant[i] = 0.0;
                        }
                     }
                     bad_samples++;
                  }
               } else {
                  skipped++;
               }
            }
            if (any)
               covered_px++;
         }
      }

      CHECK(covered_samples > 1000, "triangle covers samples (%d, %ux)",
            covered_samples, nsamples);
      printf("  %d uncovered-sample / near-edge sample slots skipped\n",
             skipped);
      printf("  worst |error| %.6f, %d of %d covered samples wrong\n", sworst,
             bad_samples, covered_samples);
      if (bad_samples) {
         printf("  first [%d][%d] sample %d: got (%.4f %.4f %.4f %.4f) "
                "want (%.4f %.4f %.4f %.4f)\n", sfbx, sfby, sfbs, sfgot[0],
                sfgot[1], sfgot[2], sfgot[3], sfwant[0], sfwant[1],
                sfwant[2], sfwant[3]);
      }
      CHECK(bad_samples == 0, "every covered sample matches the CPU "
            "reference at its standard sample position");

      if (bad_samples == 0) {
         printf("\nRESULT: BARY-SAMPLE-OK  sample input and "
                "interpolateAtSample match on all %d covered samples "
                "(%ux MSAA, %d pixels)\n", covered_samples, nsamples,
                covered_px);
         return 0;
      }
      printf("\nRESULT: BARY-SAMPLE-MISMATCH  %d of %d covered samples "
             "wrong\n", bad_samples, covered_samples);
      return 1;
   }
}
