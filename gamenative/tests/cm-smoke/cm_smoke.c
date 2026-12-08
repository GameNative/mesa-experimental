/*
 * cm_smoke — is the P5 cooperative-matrix lowering numerically right?
 *
 * P5 is code-complete: 16/16 intrinsics and 6/6 call ops lower, the extension
 * and its twelve properties are reachable behind TU_COOPMAT. The one gate the
 * port never cleared is a device number — "the 64x16x64 muladd comparison
 * against a CPU reference" (LOG.md, 2026-12-06). This is that check.
 *
 * It computes C = A * B in the exact configuration the driver advertises
 * (VkCooperativeMatrixPropertiesKHR: M=64 N=64 K=8, float32 A/B/C, scope
 * subgroup), then compares all 4096 elements against a CPU reference. Every
 * input is a small integer, so the correct result is exactly representable in
 * float32 and any deviation is the lowering's, not rounding's.
 *
 * Run with TU_COOPMAT=1, or the extension is not advertised:
 *   TU_COOPMAT=1 ./cm_smoke /data/local/tmp/turnip/libvulkan_freedreno.so
 *
 * Entry points are resolved from .symtab plus the dlopen load bias: turnip
 * exports nothing through .dynsym, so the Vulkan loader cannot open it. Same
 * approach as ../mesh-smoke.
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

#include "cm_spv.h"

#ifndef CM_N
#define CM_N 16
#endif
#define M 64
#define N CM_N
#define K 8

/* Two shader variants are embedded for each N: element-at-a-time and
 * coopMatLoad/coopMatStore.  They exercise entirely different lowerings, so
 * both are selectable at run time. */
static int loadstore;
static const uint32_t *spv_code;
static uint32_t spv_len;

#define A_FLOATS (M * K)
#define B_FLOATS (K * N)
#define C_FLOATS (M * N)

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

/* .symtab survives --strip-debug but not --strip-all: build with MESA_SYM=1. */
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
         const char *n = (const char *) file_bytes + strh->sh_offset +
                         syms[j].st_name;
         if (strcmp(n, name) == 0)
            return (void *) (load_bias + syms[j].st_value);
      }
   }
   return NULL;
}

static PFN_GIPA gipa;
static PFN_GDPA gdpa;
static VkInstance inst;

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

static void
fill_inputs(float *a, float *b)
{
   for (int i = 0; i < M; i++)
      for (int k = 0; k < K; k++)
         a[i * K + k] = (float) (((i * 3 + k * 7) % 13) - 6);
   for (int k = 0; k < K; k++)
      for (int j = 0; j < N; j++)
         b[k * N + j] = (float) (((k * 5 + j * 11) % 9) - 4);
}

/* The accumulator's initial contents, for the coopMatLoad/Store variant, which
 * reads C from the buffer instead of zeroing it.  Small, non-zero and
 * position-dependent: zero would let a load that always read offset 0 look
 * plausible, and any constant would hide a transposed or mis-strided load.
 */
static float
c0_of(int i)
{
   return (float) ((i % 7) - 3);
}

int
main(int argc, char **argv)
{
   setvbuf(stdout, NULL, _IONBF, 0);

   const char *drv = argc > 1 ? argv[1] : "/data/local/tmp/turnip/libvulkan_freedreno.so";
   want_path = drv;

   loadstore = getenv("CM_LOADSTORE") != NULL;
#if N == 64
   spv_code = loadstore ? cm_spv_n64_ls1 : cm_spv_n64_ls0;
   spv_len = loadstore ? CM_SPV_N64_LS1_LEN : CM_SPV_N64_LS0_LEN;
#elif N == 32
   spv_code = loadstore ? cm_spv_n32_ls1 : cm_spv_n32_ls0;
   spv_len = loadstore ? CM_SPV_N32_LS1_LEN : CM_SPV_N32_LS0_LEN;
#else
   spv_code = loadstore ? cm_spv_n16_ls1 : cm_spv_n16_ls0;
   spv_len = loadstore ? CM_SPV_N16_LS1_LEN : CM_SPV_N16_LS0_LEN;
#endif

   printf("cm_smoke: %s  [C(%dx%d) = A(%dx%d) * B(%dx%d), float32, %s]\n",
          drv, M, N, M, K, K, N,
          loadstore ? "coopMatLoad/coopMatStore" : "elementwise");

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
   long len = ftell(f);
   fseek(f, 0, SEEK_SET);
   file_bytes = malloc(len);
   if (fread(file_bytes, 1, len, f) != (size_t) len) {
      printf("short read\n");
      return 2;
   }
   fclose(f);

   dl_iterate_phdr(phdr_cb, NULL);
   if (!load_bias) {
      printf("load bias not found for %s\n", drv);
      return 2;
   }

   gipa = (PFN_GIPA) sym_lookup("vk_icdGetInstanceProcAddr");
   if (!gipa) {
      printf("no vk_icdGetInstanceProcAddr in .symtab (stripped with "
             "--strip-all?)\n");
      return 2;
   }

   /* ---------------------------------------------------------------- instance */
   VkApplicationInfo app = {
      .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
      .apiVersion = VK_API_VERSION_1_3,
   };

   int have_debug_utils = 0;
   PFN_vkEnumerateInstanceExtensionProperties enum_iext =
      (PFN_vkEnumerateInstanceExtensionProperties)
         gipa(NULL, "vkEnumerateInstanceExtensionProperties");
   if (enum_iext) {
      uint32_t iext_count = 0;
      if (enum_iext(NULL, &iext_count, NULL) == VK_SUCCESS && iext_count) {
         VkExtensionProperties *iexts = calloc(iext_count, sizeof(*iexts));
         enum_iext(NULL, &iext_count, iexts);
         have_debug_utils =
            has_extension(iexts, iext_count, VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
         free(iexts);
      }
   }

   const char *ienable[1] = { VK_EXT_DEBUG_UTILS_EXTENSION_NAME };
   VkInstanceCreateInfo ici = {
      .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
      .pApplicationInfo = &app,
      .enabledExtensionCount = have_debug_utils ? 1u : 0u,
      .ppEnabledExtensionNames = have_debug_utils ? ienable : NULL,
   };
   PFN_vkCreateInstance create_instance =
      (PFN_vkCreateInstance) gipa(NULL, "vkCreateInstance");
   VkResult r = create_instance(&ici, NULL, &inst);
   if (r != VK_SUCCESS) {
      printf("vkCreateInstance -> %d\n", r);
      return 2;
   }

   if (have_debug_utils) {
      PFN_vkCreateDebugUtilsMessengerEXT create_msgr =
         (PFN_vkCreateDebugUtilsMessengerEXT)
            gipa(inst, "vkCreateDebugUtilsMessengerEXT");
      if (create_msgr) {
         VkDebugUtilsMessengerCreateInfoEXT mc = {
            .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT,
            .messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_VERBOSE_BIT_EXT |
                               VK_DEBUG_UTILS_MESSAGE_SEVERITY_INFO_BIT_EXT |
                               VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
                               VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT,
            .messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                           VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                           VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT,
            .pfnUserCallback = debug_cb,
         };
         VkDebugUtilsMessengerEXT msgr;
         create_msgr(inst, &mc, NULL, &msgr);
      }
   }

   /* --------------------------------------------------------------- physical */
   PFN_vkEnumeratePhysicalDevices enum_pd =
      (PFN_vkEnumeratePhysicalDevices) gipa(inst, "vkEnumeratePhysicalDevices");
   uint32_t pd_count = 0;
   enum_pd(inst, &pd_count, NULL);
   VkPhysicalDevice pds[8];
   if (pd_count > 8)
      pd_count = 8;
   enum_pd(inst, &pd_count, pds);
   VkPhysicalDevice pd = pds[0];

   PFN_vkGetPhysicalDeviceProperties get_props =
      (PFN_vkGetPhysicalDeviceProperties)
         gipa(inst, "vkGetPhysicalDeviceProperties");
   VkPhysicalDeviceProperties props;
   get_props(pd, &props);
   printf("device: %s  api %u.%u.%u\n", props.deviceName,
          VK_VERSION_MAJOR(props.apiVersion), VK_VERSION_MINOR(props.apiVersion),
          VK_VERSION_PATCH(props.apiVersion));

   PFN_vkEnumerateDeviceExtensionProperties enum_ext =
      (PFN_vkEnumerateDeviceExtensionProperties)
         gipa(inst, "vkEnumerateDeviceExtensionProperties");
   uint32_t ext_count = 0;
   enum_ext(pd, NULL, &ext_count, NULL);
   VkExtensionProperties *exts = calloc(ext_count, sizeof(*exts));
   enum_ext(pd, NULL, &ext_count, exts);

   const bool have_cm =
      has_extension(exts, ext_count, VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME);
   CHECK(have_cm, "VK_KHR_cooperative_matrix advertised (%u extensions total)",
         ext_count);
   if (!have_cm) {
      printf("\nRESULT: NO-COOPMAT-EXTENSION  (set TU_COOPMAT=1)\n");
      return 1;
   }

   PFN_vkGetPhysicalDeviceFeatures2 get_feat2 =
      (PFN_vkGetPhysicalDeviceFeatures2) gipa(inst, "vkGetPhysicalDeviceFeatures2");
   VkPhysicalDeviceCooperativeMatrixFeaturesKHR cm_feat = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR,
   };
   VkPhysicalDeviceSubgroupProperties sub_props = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES,
   };
   VkPhysicalDeviceFeatures2 feat2 = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
      .pNext = &cm_feat,
   };
   get_feat2(pd, &feat2);
   CHECK(cm_feat.cooperativeMatrix, "cooperativeMatrix feature reported");
   if (!cm_feat.cooperativeMatrix) {
      printf("\nRESULT: NO-COOPMAT-FEATURE\n");
      return 1;
   }

   PFN_vkGetPhysicalDeviceProperties2 get_props2 =
      (PFN_vkGetPhysicalDeviceProperties2) gipa(inst, "vkGetPhysicalDeviceProperties2");
   VkPhysicalDeviceProperties2 props2 = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
      .pNext = &sub_props,
   };
   get_props2(pd, &props2);
   printf("subgroupSize=%u  supportedStages=0x%x\n", sub_props.subgroupSize,
          sub_props.supportedStages);

   /* the properties list: find the configuration this shader is written for */
   PFN_vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR get_cm_props =
      (PFN_vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR)
         gipa(inst, "vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR");
   if (!get_cm_props) {
      printf("no vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR\n");
      return 2;
   }
   uint32_t cm_count = 0;
   r = get_cm_props(pd, &cm_count, NULL);
   CHECK(r == VK_SUCCESS && cm_count > 0, "properties query -> %d, %u entries",
         r, cm_count);
   if (!cm_count) {
      printf("\nRESULT: NO-COOPMAT-PROPERTIES\n");
      return 1;
   }
   VkCooperativeMatrixPropertiesKHR *cm_props = calloc(cm_count, sizeof(*cm_props));
   for (uint32_t i = 0; i < cm_count; i++)
      cm_props[i].sType = VK_STRUCTURE_TYPE_COOPERATIVE_MATRIX_PROPERTIES_KHR;
   get_cm_props(pd, &cm_count, cm_props);

   bool shape_ok = false;
   for (uint32_t i = 0; i < cm_count; i++) {
      printf("  prop  M=%2u N=%2u K=%2u  A=%d B=%d C=%d R=%d  scope=%d sat=%u\n",
             cm_props[i].MSize, cm_props[i].NSize, cm_props[i].KSize,
             cm_props[i].AType, cm_props[i].BType, cm_props[i].CType,
             cm_props[i].ResultType, cm_props[i].scope,
             cm_props[i].saturatingAccumulation);
      if (cm_props[i].MSize == M && cm_props[i].NSize == N &&
          cm_props[i].KSize == K &&
          cm_props[i].AType == VK_COMPONENT_TYPE_FLOAT32_KHR &&
          cm_props[i].BType == VK_COMPONENT_TYPE_FLOAT32_KHR &&
          cm_props[i].CType == VK_COMPONENT_TYPE_FLOAT32_KHR &&
          cm_props[i].ResultType == VK_COMPONENT_TYPE_FLOAT32_KHR &&
          cm_props[i].scope == VK_SCOPE_SUBGROUP_KHR)
         shape_ok = true;
   }
   CHECK(shape_ok, "the advertised set contains M=%d N=%d K=%d float32", M, N, K);
   if (!shape_ok) {
      printf("\nRESULT: NO-MATCHING-SHAPE\n");
      return 1;
   }

   if (sub_props.subgroupSize != 64) {
      printf("\nRESULT: SUBGROUP-SIZE %u  (shader assumes 64)\n",
             sub_props.subgroupSize);
      return 1;
   }

   /* ----------------------------------------------------------------- device */
   uint32_t qfam_count = 0;
   PFN_vkGetPhysicalDeviceQueueFamilyProperties get_qf =
      (PFN_vkGetPhysicalDeviceQueueFamilyProperties)
         gipa(inst, "vkGetPhysicalDeviceQueueFamilyProperties");
   get_qf(pd, &qfam_count, NULL);
   VkQueueFamilyProperties *qfs = calloc(qfam_count, sizeof(*qfs));
   get_qf(pd, &qfam_count, qfs);
   uint32_t qfam = 0;
   for (uint32_t i = 0; i < qfam_count; i++)
      if (qfs[i].queueFlags & VK_QUEUE_COMPUTE_BIT) {
         qfam = i;
         break;
      }

   float prio = 1.0f;
   VkDeviceQueueCreateInfo qci = {
      .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
      .queueFamilyIndex = qfam,
      .queueCount = 1,
      .pQueuePriorities = &prio,
   };
   VkPhysicalDeviceCooperativeMatrixFeaturesKHR dev_cm = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR,
      .cooperativeMatrix = VK_TRUE,
   };
   VkPhysicalDeviceFeatures2 dev_feat2 = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
      .pNext = &dev_cm,
   };
   const char *dev_exts[] = { VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME };
   VkDeviceCreateInfo dci = {
      .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .pNext = &dev_feat2,
      .queueCreateInfoCount = 1,
      .pQueueCreateInfos = &qci,
      .enabledExtensionCount = 1,
      .ppEnabledExtensionNames = dev_exts,
   };
   PFN_vkCreateDevice create_device =
      (PFN_vkCreateDevice) gipa(inst, "vkCreateDevice");
   VkDevice dev = VK_NULL_HANDLE;
   r = create_device(pd, &dci, NULL, &dev);
   CHECK(r == VK_SUCCESS, "vkCreateDevice with cooperativeMatrix (-> %d)", r);
   if (r != VK_SUCCESS) {
      printf("\nRESULT: DEVICE-CREATE-FAILED %d\n", r);
      return 1;
   }

   gdpa = (PFN_GDPA) gipa(inst, "vkGetDeviceProcAddr");
#define D(fn) ((PFN_##fn) gdpa(dev, #fn))

   VkQueue queue;
   ((PFN_vkGetDeviceQueue) gdpa(dev, "vkGetDeviceQueue"))
      (dev, qfam, 0, &queue);

   /* ----------------------------------------------------------------- buffer */
   const VkDeviceSize a_off = 0;
   const VkDeviceSize b_off = A_FLOATS * sizeof(float);
   const VkDeviceSize c_off = (A_FLOATS + B_FLOATS) * sizeof(float);
   const VkDeviceSize total = (A_FLOATS + B_FLOATS + C_FLOATS) * sizeof(float);

   VkBufferCreateInfo bci = {
      .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
      .size = total,
      .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
      .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
   };
   VkBuffer buf;
   r = D(vkCreateBuffer)(dev, &bci, NULL, &buf);
   CHECK(r == VK_SUCCESS, "vkCreateBuffer (%llu B) -> %d",
         (unsigned long long) total, r);
   if (r != VK_SUCCESS) {
      printf("\nRESULT: BUFFER-FAILED %d\n", r);
      return 1;
   }

   PFN_vkGetBufferMemoryRequirements get_req =
      (PFN_vkGetBufferMemoryRequirements) gdpa(dev, "vkGetBufferMemoryRequirements");
   VkMemoryRequirements req;
   get_req(dev, buf, &req);

   PFN_vkGetPhysicalDeviceMemoryProperties get_mp =
      (PFN_vkGetPhysicalDeviceMemoryProperties)
         gipa(inst, "vkGetPhysicalDeviceMemoryProperties");
   VkPhysicalDeviceMemoryProperties mp;
   get_mp(pd, &mp);
   uint32_t mt = UINT32_MAX;
   for (int pass = 0; pass < 2 && mt == UINT32_MAX; pass++) {
      const VkMemoryPropertyFlags want =
         pass == 0 ? (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                      VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)
                   : VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
      for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
         if (!(req.memoryTypeBits & (1u << i)))
            continue;
         if ((mp.memoryTypes[i].propertyFlags & want) == want) {
            mt = i;
            break;
         }
      }
   }
   CHECK(mt != UINT32_MAX, "host-visible memory type found (%u)", mt);
   if (mt == UINT32_MAX) {
      printf("\nRESULT: NO-HOST-MEMORY\n");
      return 1;
   }
   const bool coherent = (mp.memoryTypes[mt].propertyFlags &
                          VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;

   VkMemoryAllocateInfo mai = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = req.size,
      .memoryTypeIndex = mt,
   };
   VkDeviceMemory mem;
   r = D(vkAllocateMemory)(dev, &mai, NULL, &mem);
   CHECK(r == VK_SUCCESS, "vkAllocateMemory -> %d", r);
   r = D(vkBindBufferMemory)(dev, buf, mem, 0);
   CHECK(r == VK_SUCCESS, "vkBindBufferMemory -> %d", r);

   void *map;
   r = D(vkMapMemory)(dev, mem, 0, VK_WHOLE_SIZE, 0, &map);
   CHECK(r == VK_SUCCESS, "vkMapMemory -> %d", r);
   if (r != VK_SUCCESS) {
      printf("\nRESULT: MAP-FAILED %d\n", r);
      return 1;
   }

   float *host = map;
   {
      float a[A_FLOATS], b[B_FLOATS];
      fill_inputs(a, b);
      memcpy(host, a, sizeof(a));
      memcpy(host + A_FLOATS, b, sizeof(b));
   }
   /* What the output buffer starts as has to be able to expose a shader that
    * never wrote it.  Elementwise: NaN, which can never equal a reference.
    * Load/store: a small non-zero pattern, because that variant *reads* C from
    * this buffer and accumulates into it -- NaN there would poison every result
    * instead of detecting anything.
    */
   for (unsigned i = 0; i < C_FLOATS; i++)
      host[A_FLOATS + B_FLOATS + i] = loadstore ? c0_of((int) i) : NAN;
   if (!coherent) {
      VkMappedMemoryRange mr = {
         .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
         .memory = mem,
         .offset = 0,
         .size = VK_WHOLE_SIZE,
      };
      D(vkFlushMappedMemoryRanges)(dev, 1, &mr);
   }

   /* ------------------------------------------------------------- descriptors */
   VkDescriptorSetLayoutBinding binds[3];
   for (int i = 0; i < 3; i++) {
      binds[i] = (VkDescriptorSetLayoutBinding) {
         .binding = i,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
         .descriptorCount = 1,
         .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
      };
   }
   VkDescriptorSetLayoutCreateInfo dsl_ci = {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
      .bindingCount = 3,
      .pBindings = binds,
   };
   VkDescriptorSetLayout dsl;
   r = D(vkCreateDescriptorSetLayout)(dev, &dsl_ci, NULL, &dsl);
   CHECK(r == VK_SUCCESS, "descriptor set layout -> %d", r);

   VkDescriptorPoolSize pool_size = {
      .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
      .descriptorCount = 3,
   };
   VkDescriptorPoolCreateInfo dp_ci = {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
      .maxSets = 1,
      .poolSizeCount = 1,
      .pPoolSizes = &pool_size,
   };
   VkDescriptorPool dp;
   r = D(vkCreateDescriptorPool)(dev, &dp_ci, NULL, &dp);
   CHECK(r == VK_SUCCESS, "descriptor pool -> %d", r);

   VkDescriptorSetAllocateInfo dsa = {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
      .descriptorPool = dp,
      .descriptorSetCount = 1,
      .pSetLayouts = &dsl,
   };
   VkDescriptorSet ds;
   r = D(vkAllocateDescriptorSets)(dev, &dsa, &ds);
   CHECK(r == VK_SUCCESS, "descriptor set -> %d", r);

   const VkDeviceSize offs[3] = { a_off, b_off, c_off };
   const VkDeviceSize lens[3] = { A_FLOATS * sizeof(float),
                                  B_FLOATS * sizeof(float),
                                  C_FLOATS * sizeof(float) };
   VkDescriptorBufferInfo bi[3];
   VkWriteDescriptorSet writes[3];
   for (int i = 0; i < 3; i++) {
      bi[i] = (VkDescriptorBufferInfo) {
         .buffer = buf, .offset = offs[i], .range = lens[i],
      };
      writes[i] = (VkWriteDescriptorSet) {
         .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
         .dstSet = ds,
         .dstBinding = i,
         .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
         .pBufferInfo = &bi[i],
      };
   }
   D(vkUpdateDescriptorSets)(dev, 3, writes, 0, NULL);

   /* ---------------------------------------------------------------- pipeline */
   VkShaderModuleCreateInfo sm_ci = {
      .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
      .codeSize = spv_len,
      .pCode = spv_code,
   };
   VkShaderModule sm;
   r = D(vkCreateShaderModule)(dev, &sm_ci, NULL, &sm);
   CHECK(r == VK_SUCCESS, "vkCreateShaderModule (%u B) -> %d", spv_len, r);
   if (r != VK_SUCCESS) {
      printf("\nRESULT: SHADER-MODULE-FAILED %d\n", r);
      return 1;
   }

   VkPipelineLayoutCreateInfo pl_ci = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
      .setLayoutCount = 1,
      .pSetLayouts = &dsl,
   };
   VkPipelineLayout pl;
   r = D(vkCreatePipelineLayout)(dev, &pl_ci, NULL, &pl);
   CHECK(r == VK_SUCCESS, "pipeline layout -> %d", r);

   VkComputePipelineCreateInfo cp_ci = {
      .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
      .stage = {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
         .stage = VK_SHADER_STAGE_COMPUTE_BIT,
         .module = sm,
         .pName = "main",
      },
      .layout = pl,
   };
   VkPipeline pipe = VK_NULL_HANDLE;
   r = D(vkCreateComputePipelines)(dev, VK_NULL_HANDLE, 1, &cp_ci, NULL, &pipe);
   CHECK(r == VK_SUCCESS, "vkCreateComputePipelines -> %d", r);
   if (r != VK_SUCCESS) {
      printf("\nRESULT: PIPELINE-FAILED %d\n", r);
      return 1;
   }

   /* --------------------------------------------------------------- dispatch */
   VkCommandPoolCreateInfo cpool_ci = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
      .queueFamilyIndex = qfam,
   };
   VkCommandPool cpool;
   D(vkCreateCommandPool)(dev, &cpool_ci, NULL, &cpool);
   VkCommandBufferAllocateInfo cba = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
      .commandPool = cpool,
      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
      .commandBufferCount = 1,
   };
   VkCommandBuffer cb;
   D(vkAllocateCommandBuffers)(dev, &cba, &cb);

   VkCommandBufferBeginInfo cbb = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
      .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
   };
   D(vkBeginCommandBuffer)(cb, &cbb);
   D(vkCmdBindPipeline)(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
   D(vkCmdBindDescriptorSets)(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1,
                              &ds, 0, NULL);
   D(vkCmdDispatch)(cb, 1, 1, 1);
   D(vkEndCommandBuffer)(cb);

   VkSubmitInfo si = {
      .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
      .commandBufferCount = 1,
      .pCommandBuffers = &cb,
   };
   r = D(vkQueueSubmit)(queue, 1, &si, VK_NULL_HANDLE);
   CHECK(r == VK_SUCCESS, "vkQueueSubmit -> %d", r);
   r = D(vkQueueWaitIdle)(queue);
   CHECK(r == VK_SUCCESS, "vkQueueWaitIdle -> %d", r);
   if (r != VK_SUCCESS) {
      printf("\nRESULT: DISPATCH-FAILED %d\n", r);
      return 1;
   }

   if (!coherent) {
      VkMappedMemoryRange mr = {
         .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
         .memory = mem,
         .offset = 0,
         .size = VK_WHOLE_SIZE,
      };
      D(vkInvalidateMappedMemoryRanges)(dev, 1, &mr);
   }

   /* ----------------------------------------------------------------- compare */
   float a[A_FLOATS], b[B_FLOATS];
   fill_inputs(a, b);
   const float *got = host + A_FLOATS + B_FLOATS;

   int bad = 0, first = -1, first_row = 0, first_col = 0;
   double worst = 0.0;
   for (int i = 0; i < M; i++) {
      for (int j = 0; j < N; j++) {
         float want = loadstore ? c0_of(i * N + j) : 0.0f;
         for (int k = 0; k < K; k++)
            want += a[i * K + k] * b[k * N + j];
         const float g = got[i * N + j];
         const double err = fabs((double) g - (double) want);
         if (err > worst)
            worst = err;
         if (err > 1e-3) {
            if (bad == 0) {
               first = i * N + j;
               first_row = i;
               first_col = j;
               printf("  first mismatch [%d][%d]: got %.6f want %.6f\n",
                      i, j, g, want);
            }
            bad++;
         }
      }
   }

   printf("  %d of %d elements wrong, worst |error| %.6g\n", bad, C_FLOATS, worst);

   /* The first row of each side, printed whether or not the compare passed: a
    * wrong answer is usually diagnosable from the shape of the first few
    * values (all zero = nothing stored, NaN = never written, a shifted
    * sequence = an index or a transpose), and the alternative is another
    * build-and-run cycle on the device to find out.
    */
   if (bad) {
      printf("  got  [0][0..7]:");
      for (int j = 0; j < 8; j++)
         printf(" %8.3f", got[j]);
      printf("\n  want [0][0..7]:");
      for (int j = 0; j < 8; j++) {
         float want = loadstore ? c0_of(j) : 0.0f;
         for (int k = 0; k < K; k++)
            want += a[k] * b[k * N + j];
         printf(" %8.3f", want);
      }
      printf("\n  got  [1][0..7]:");
      for (int j = 0; j < 8; j++)
         printf(" %8.3f", got[N + j]);
      printf("\n  want [1][0..7]:");
      for (int j = 0; j < 8; j++) {
         float want = loadstore ? c0_of(N + j) : 0.0f;
         for (int k = 0; k < K; k++)
            want += a[K + k] * b[k * N + j];
         printf(" %8.3f", want);
      }
      printf("\n");
   }

   /* Full matrix on request: a wrong answer that is a permutation or a
    * transposition is invisible in the first row, and guessing at it costs a
    * build and a device run per guess.
    */
   if (getenv("CM_DUMP")) {
      for (int i = 0; i < M; i++) {
         for (int j = 0; j < N; j++) {
            float want = loadstore ? c0_of(i * N + j) : 0.0f;
            for (int k = 0; k < K; k++)
               want += a[i * K + k] * b[k * N + j];
            printf("DUMP %d %d %.6f %.6f\n", i, j, got[i * N + j], want);
         }
      }
   }

   CHECK(bad == 0, "every element matches the CPU reference");
   (void) first;

   if (bad == 0) {
      printf("\nRESULT: COOPMAT-OK  %dx%dx%d float32 muladd is correct (%s)\n",
             M, N, K, loadstore ? "coopMatLoad/Store" : "elementwise");
      return 0;
   }
   printf("\nRESULT: COOPMAT-MISMATCH  %d/%d elements wrong (first [%d][%d])\n",
          bad, C_FLOATS, first_row, first_col);
   return 1;
}
