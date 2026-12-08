/*
 * mesh_smoke — does a VK_EXT_mesh_shader pipeline actually draw?
 *
 * The P6 port (tu_mesh_aqe, tu_nir_lower_mesh, the AQE dispatch packet) has
 * only ever been checked by a host-side arithmetic test of the output tables.
 * No title on this device can reach the path: vkd3d-proton requires both
 * meshShader and taskShader before it reports D3D12_MESH_SHADER_TIER_1, and we
 * advertise only meshShader. So the only way to exercise the port is to drive
 * Vulkan directly.
 *
 * What this does, in one dispatch:
 *   - creates a 64x64 RGBA8 image, clears it to black, renders one mesh
 *     workgroup that emits one full-viewport triangle, fragment shader writes
 *     opaque green, then reads the centre pixel back.
 *   - green  = mesh stage created, dispatched, rasterised and fed to the FS.
 *   - black  = the draw did nothing; anything else = the colour path is wrong.
 *
 * The driver has to be loaded by hand: turnip exports no dynamic symbols at all
 * (.dynsym holds one object, HMI), so the Vulkan loader cannot open it. Entry
 * points are resolved from .symtab plus the dlopen load bias, which is what
 * this file's loader does (same approach as the vkprobe harness).
 *
 * Run with TU_MESH=1 in the environment, or the extension is not advertised:
 *   TU_MESH=1 ./mesh_smoke /data/local/tmp/turnip/libvulkan_freedreno.so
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

#include "mesh_spv.h"
#include "frag_spv.h"
#include "task_spv.h"
#include "task_noemit_spv.h"

#define WIDTH  64
#define HEIGHT 64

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

#define G(fn) ((PFN_##fn) gipa(inst, #fn))
#define D(fn) ((PFN_##fn) gdpa(dev, #fn))

static int
has_extension(const VkExtensionProperties *props, uint32_t count,
              const char *name)
{
   for (uint32_t i = 0; i < count; i++)
      if (strcmp(props[i].extensionName, name) == 0)
         return 1;
   return 0;
}

static uint32_t
memory_type_for(VkPhysicalDevice pd, uint32_t bits,
                VkMemoryPropertyFlags want, VkMemoryPropertyFlags avoid)
{
   VkPhysicalDeviceMemoryProperties mp;
   PFN_vkGetPhysicalDeviceMemoryProperties get_mp =
      (PFN_vkGetPhysicalDeviceMemoryProperties)
         gipa(inst, "vkGetPhysicalDeviceMemoryProperties");
   get_mp(pd, &mp);

   for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
      if (!(bits & (1u << i)))
         continue;
      VkMemoryPropertyFlags f = mp.memoryTypes[i].propertyFlags;
      if ((f & want) == want && (f & avoid) == 0)
         return i;
   }
   return UINT32_MAX;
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

int
main(int argc, char **argv)
{
   setvbuf(stdout, NULL, _IONBF, 0);

   const char *drv = argc > 1 ? argv[1] : "/data/local/tmp/turnip/libvulkan_freedreno.so";
   want_path = drv;

   /* --task puts a task stage in front of the mesh stage. P8 lowers the task
    * shader but does not implement the AQE task dispatch, so a task shader that
    * still contains launch_mesh_workgroups must be refused at pipeline
    * creation. See task.task. */
   /* 0 = no task stage, 1 = task stage that launches mesh workgroups (must be
    * refused), 2 = task stage that does not (must be created). */
   int task_mode = 0;
   bool dump_exts = false;
   for (int i = 2; i < argc; i++) {
      if (strcmp(argv[i], "--task") == 0)
         task_mode = 1;
      else if (strcmp(argv[i], "--task-noemit") == 0)
         task_mode = 2;
      else if (strcmp(argv[i], "--exts") == 0)
         dump_exts = true;
   }
   const bool want_task = task_mode != 0;

   printf("mesh_smoke: %s%s\n", drv,
          task_mode == 1 ? "  [task stage: launches mesh]"
        : task_mode == 2 ? "  [task stage: no launch]" : "");

   printf("[A_open]\n");
   void *h = dlopen(drv, RTLD_NOW | RTLD_LOCAL);
   if (!h) {
      printf("dlopen failed: %s\n", dlerror());
      return 2;
   }

   /* the file on disk, for .symtab */
   printf("[B_open_ok]\n");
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

   printf("[C_read_ok]\n");
   dl_iterate_phdr(phdr_cb, NULL);
   if (!load_bias) {
      printf("load bias not found for %s\n", drv);
      return 2;
   }

   printf("[D_bias_ok]\n");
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

   printf("[E_sym_ok]\n");
   /* A debug messenger is the only way to see the driver's own messages: with
    * MESA_DEBUG=0 and no messenger, __vk_log_impl returns before printing, so a
    * VK_ERROR_* from deep inside the driver arrives with no explanation. */
   /* Not every ICD exposes this at instance-less level; turnip may return NULL,
    * so do not call it blind. */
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
   if (!create_instance) {
      printf("no vkCreateInstance\n");
      return 2;
   }
   VkResult r = create_instance(&ici, NULL, &inst);
   if (r != VK_SUCCESS) {
      printf("vkCreateInstance -> %d (%s)\n", r,
             r == VK_ERROR_INCOMPATIBLE_DRIVER ? "INCOMPATIBLE_DRIVER" : "?");
      return 2;
   }

   /* --------------------------------------------------------------- physical */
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
   printf("device: %s  api %u.%u.%u  driverVersion 0x%08x\n", props.deviceName,
          VK_VERSION_MAJOR(props.apiVersion), VK_VERSION_MINOR(props.apiVersion),
          VK_VERSION_PATCH(props.apiVersion), props.driverVersion);

   PFN_vkEnumerateDeviceExtensionProperties enum_ext =
      (PFN_vkEnumerateDeviceExtensionProperties)
         gipa(inst, "vkEnumerateDeviceExtensionProperties");
   uint32_t ext_count = 0;
   enum_ext(pd, NULL, &ext_count, NULL);
   VkExtensionProperties *exts = calloc(ext_count, sizeof(*exts));
   enum_ext(pd, NULL, &ext_count, exts);

   int have_mesh = has_extension(exts, ext_count, VK_EXT_MESH_SHADER_EXTENSION_NAME);

   if (dump_exts) {
      for (uint32_t i = 0; i < ext_count; i++)
         printf("%s\n", exts[i].extensionName);
      return 0;
   }

   CHECK(have_mesh, "VK_EXT_mesh_shader advertised (%u extensions total)",
         ext_count);
   if (!have_mesh) {
      printf("\nRESULT: NO-MESH-EXTENSION  (set TU_MESH=1)\n");
      return 1;
   }

   PFN_vkGetPhysicalDeviceFeatures2 get_feat2 =
      (PFN_vkGetPhysicalDeviceFeatures2)
         gipa(inst, "vkGetPhysicalDeviceFeatures2");
   VkPhysicalDeviceMeshShaderFeaturesEXT mesh_feat = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT,
   };
   VkPhysicalDeviceFeatures2 feat2 = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
      .pNext = &mesh_feat,
   };
   get_feat2(pd, &feat2);
   CHECK(mesh_feat.meshShader, "meshShader feature reported");
   printf("        taskShader=%u  multiviewMeshShader=%u  "
          "primitiveFragmentShadingRateMeshShader=%u\n",
          mesh_feat.taskShader, mesh_feat.multiviewMeshShader,
          mesh_feat.primitiveFragmentShadingRateMeshShader);
   if (!mesh_feat.meshShader) {
      printf("\nRESULT: NO-MESH-FEATURE\n");
      return 1;
   }

   PFN_vkEnumerateDeviceExtensionProperties unused = enum_ext;
   (void) unused;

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
      if (qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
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
   VkPhysicalDeviceFeatures2 dev_feat2 = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
   };
   VkPhysicalDeviceDynamicRenderingFeatures dyn = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES,
      .dynamicRendering = VK_TRUE,
   };
   VkPhysicalDeviceMeshShaderFeaturesEXT dev_mesh = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT,
      .meshShader = VK_TRUE,
   };
   dev_feat2.pNext = &dyn;
   dyn.pNext = &dev_mesh;

   const char *dev_exts[] = { VK_EXT_MESH_SHADER_EXTENSION_NAME };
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
   CHECK(r == VK_SUCCESS, "vkCreateDevice with meshShader (-> %d)", r);
   if (r != VK_SUCCESS) {
      printf("\nRESULT: DEVICE-CREATE-FAILED %d\n", r);
      return 1;
   }

   gdpa = (PFN_GDPA) gipa(inst, "vkGetDeviceProcAddr");

   VkQueue queue;
   ((PFN_vkGetDeviceQueue) gdpa(dev, "vkGetDeviceQueue"))(dev, qfam, 0, &queue);

   /* ------------------------------------------------------------------ image */
   VkImageCreateInfo img_ci = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
      .imageType = VK_IMAGE_TYPE_2D,
      .format = VK_FORMAT_R8G8B8A8_UNORM,
      .extent = { WIDTH, HEIGHT, 1 },
      .mipLevels = 1,
      .arrayLayers = 1,
      .samples = VK_SAMPLE_COUNT_1_BIT,
      .tiling = VK_IMAGE_TILING_OPTIMAL,
      .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
   };
   VkImage image;
   r = D(vkCreateImage)(dev, &img_ci, NULL, &image);
   CHECK(r == VK_SUCCESS, "vkCreateImage (-> %d)", r);

   VkMemoryRequirements img_req;
   D(vkGetImageMemoryRequirements)(dev, image, &img_req);
   uint32_t img_mt = memory_type_for(pd, img_req.memoryTypeBits,
                                     VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
   VkMemoryAllocateInfo img_ai = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = img_req.size,
      .memoryTypeIndex = img_mt,
   };
   VkDeviceMemory img_mem;
   r = D(vkAllocateMemory)(dev, &img_ai, NULL, &img_mem);
   CHECK(r == VK_SUCCESS, "image memory (%llu B, type %u) (-> %d)",
         (unsigned long long) img_req.size, img_mt, r);
   D(vkBindImageMemory)(dev, image, img_mem, 0);

   VkImageViewCreateInfo view_ci = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
      .image = image,
      .viewType = VK_IMAGE_VIEW_TYPE_2D,
      .format = VK_FORMAT_R8G8B8A8_UNORM,
      .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
   };
   VkImageView view;
   r = D(vkCreateImageView)(dev, &view_ci, NULL, &view);
   CHECK(r == VK_SUCCESS, "vkCreateImageView (-> %d)", r);

   /* ------------------------------------------------------- shader + pipeline */
   VkShaderModuleCreateInfo sm_ci = {
      .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
      .codeSize = mesh_spv_len,
      .pCode = (const uint32_t *) mesh_spv,
   };
   VkShaderModule mesh_mod;
   r = D(vkCreateShaderModule)(dev, &sm_ci, NULL, &mesh_mod);
   CHECK(r == VK_SUCCESS, "mesh shader module (%u B SPIR-V) (-> %d)",
         mesh_spv_len, r);


   VkShaderModule fs_mod;
   sm_ci.codeSize = frag_spv_len;
   sm_ci.pCode = (const uint32_t *) frag_spv;
   r = D(vkCreateShaderModule)(dev, &sm_ci, NULL, &fs_mod);
   CHECK(r == VK_SUCCESS, "fragment shader module (-> %d)", r);

   VkPipelineLayoutCreateInfo pl_ci = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
   };
   VkPipelineLayout layout;
   r = D(vkCreatePipelineLayout)(dev, &pl_ci, NULL, &layout);
   CHECK(r == VK_SUCCESS, "vkCreatePipelineLayout (-> %d)", r);

   VkShaderModule task_mod = VK_NULL_HANDLE;
   if (want_task) {
      sm_ci.codeSize = task_mode == 1 ? task_spv_len : task_noemit_spv_len;
      sm_ci.pCode = (const uint32_t *) (task_mode == 1 ? task_spv
                                                      : task_noemit_spv);
      r = D(vkCreateShaderModule)(dev, &sm_ci, NULL, &task_mod);
      CHECK(r == VK_SUCCESS, "task shader module (%u B SPIR-V) (-> %d)",
            task_mode == 1 ? task_spv_len : task_noemit_spv_len, r);
   }

   VkPipelineShaderStageCreateInfo stages[3] = {
      {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
         .stage = VK_SHADER_STAGE_MESH_BIT_EXT,
         .module = mesh_mod,
         .pName = "main",
      },
      {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
         .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = fs_mod,
         .pName = "main",
      },
   };
   if (want_task) {
      /* Keep the task stage first, as a real producer would be staged. */
      stages[2].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
      stages[2].stage = VK_SHADER_STAGE_TASK_BIT_EXT;
      stages[2].module = task_mod;
      stages[2].pName = "main";
      VkPipelineShaderStageCreateInfo tmp = stages[0];
      stages[0] = stages[2];
      stages[2] = tmp;
   }
   VkPipelineVertexInputStateCreateInfo vi = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
   };
   VkPipelineInputAssemblyStateCreateInfo ia = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
      .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
   };
   VkPipelineViewportStateCreateInfo vp = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
      .viewportCount = 1,
      .scissorCount = 1,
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
      .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
   };
   VkPipelineColorBlendAttachmentState cba = {
      .colorWriteMask = 0xf,
   };
   VkPipelineColorBlendStateCreateInfo cb = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
      .attachmentCount = 1,
      .pAttachments = &cba,
   };
   VkDynamicState dyn_states[] = { VK_DYNAMIC_STATE_VIEWPORT,
                                   VK_DYNAMIC_STATE_SCISSOR };
   VkPipelineDynamicStateCreateInfo ds = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
      .dynamicStateCount = 2,
      .pDynamicStates = dyn_states,
   };
   VkPipelineRenderingCreateInfo rend_ci = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
      .colorAttachmentCount = 1,
      .pColorAttachmentFormats = &(VkFormat) { VK_FORMAT_R8G8B8A8_UNORM },
   };
   VkGraphicsPipelineCreateInfo gp_ci = {
      .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
      .pNext = &rend_ci,
      .stageCount = want_task ? 3 : 2,
      .pStages = stages,
      .pVertexInputState = &vi,
      .pInputAssemblyState = &ia,
      .pViewportState = &vp,
      .pRasterizationState = &rs,
      .pMultisampleState = &ms,
      .pColorBlendState = &cb,
      .pDynamicState = &ds,
      .layout = layout,
   };
   VkPipeline pipeline;
   r = D(vkCreateGraphicsPipelines)(dev, VK_NULL_HANDLE, 1, &gp_ci, NULL,
                                    &pipeline);
   CHECK(r == VK_SUCCESS, "mesh pipeline created (-> %d)", r);
   if (r != VK_SUCCESS) {
      if (task_mode == 1 && r == VK_ERROR_FEATURE_NOT_PRESENT) {
         /* This is P8's designed behaviour, not a failure: the task stage still
          * contains launch_mesh_workgroups after lowering, and we do not port
          * the vendor's AQE task dispatch. Refusing at creation is better than
          * a program that runs and launches nothing. */
         printf("\nRESULT: TASK-REFUSED %d  <- task stage carries "
                "launch_mesh_workgroups, refused at creation (expected)\n", r);
         return 0;
      }
      printf("\nRESULT: PIPELINE-FAILED %d  <- %s\n", r,
             want_task ? "task+mesh path broken at creation"
                       : "mesh path broken at creation");
      return 1;
   }
   if (task_mode == 2) {
      /* Expected: a task stage with no launch lowers and compiles, and nothing
       * launches the mesh workgroups, so there is no geometry to rasterise.
       * Stop here rather than reporting NO-OUTPUT, which would read as a bug. */
      printf("\nRESULT: TASK-ACCEPTED  <- task stage lowered and compiled; "
             "no launch, so no geometry\n");
      return 0;
   }

   /* ----------------------------------------------------------- readback buf */
   VkBufferCreateInfo buf_ci = {
      .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
      .size = WIDTH * HEIGHT * 4,
      .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
   };
   VkBuffer buf;
   D(vkCreateBuffer)(dev, &buf_ci, NULL, &buf);
   VkMemoryRequirements buf_req;
   D(vkGetBufferMemoryRequirements)(dev, buf, &buf_req);
   uint32_t buf_mt = memory_type_for(pd, buf_req.memoryTypeBits,
                                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                     VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0);
   VkMemoryAllocateInfo buf_ai = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = buf_req.size,
      .memoryTypeIndex = buf_mt,
   };
   VkDeviceMemory buf_mem;
   D(vkAllocateMemory)(dev, &buf_ai, NULL, &buf_mem);
   D(vkBindBufferMemory)(dev, buf, buf_mem, 0);

   /* -------------------------------------------------------------- record/sub */
   VkCommandPoolCreateInfo pool_ci = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
      .queueFamilyIndex = qfam,
   };
   VkCommandPool pool;
   D(vkCreateCommandPool)(dev, &pool_ci, NULL, &pool);
   VkCommandBufferAllocateInfo cb_ai = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
      .commandPool = pool,
      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
      .commandBufferCount = 1,
   };
   VkCommandBuffer cmd;
   D(vkAllocateCommandBuffers)(dev, &cb_ai, &cmd);

   VkCommandBufferBeginInfo begin = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
      .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
   };
   D(vkBeginCommandBuffer)(cmd, &begin);

   VkImageMemoryBarrier b1 = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
      .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
      .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .image = image,
      .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
      .srcAccessMask = 0,
      .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
   };
   D(vkCmdPipelineBarrier)(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                           VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0,
                           0, NULL, 0, NULL, 1, &b1);

   VkRenderingAttachmentInfo att = {
      .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
      .imageView = view,
      .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
      .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
      .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
      .clearValue = { .color = { .float32 = { 0.0f, 0.0f, 0.0f, 1.0f } } },
   };
   VkRenderingInfo ri = {
      .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
      .renderArea = { { 0, 0 }, { WIDTH, HEIGHT } },
      .layerCount = 1,
      .colorAttachmentCount = 1,
      .pColorAttachments = &att,
   };
   D(vkCmdBeginRendering)(cmd, &ri);

   VkViewport viewport = { 0, 0, WIDTH, HEIGHT, 0.0f, 1.0f };
   VkRect2D scissor = { { 0, 0 }, { WIDTH, HEIGHT } };
   D(vkCmdSetViewport)(cmd, 0, 1, &viewport);
   D(vkCmdSetScissor)(cmd, 0, 1, &scissor);
   D(vkCmdBindPipeline)(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);

   PFN_vkCmdDrawMeshTasksEXT draw_mesh =
      (PFN_vkCmdDrawMeshTasksEXT) gdpa(dev, "vkCmdDrawMeshTasksEXT");
   CHECK(draw_mesh != NULL, "vkCmdDrawMeshTasksEXT resolved");
   if (draw_mesh) {
      /* Control knob for fault bisection: TU_GRID=0 emits a zero grid, which
       * is the clean baseline - the dispatch only faults once a workgroup
       * actually starts. */
      const char *g = getenv("TU_GRID");
      unsigned n = g ? (unsigned) atoi(g) : 1u;
      draw_mesh(cmd, n, n, n);
   }

   D(vkCmdEndRendering)(cmd);

   VkImageMemoryBarrier b2 = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
      .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
      .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .image = image,
      .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
      .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
   };
   D(vkCmdPipelineBarrier)(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL,
                           1, &b2);

   VkBufferImageCopy region = {
      .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
      .imageExtent = { WIDTH, HEIGHT, 1 },
   };
   D(vkCmdCopyImageToBuffer)(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                             buf, 1, &region);

   r = D(vkEndCommandBuffer)(cmd);
   CHECK(r == VK_SUCCESS, "vkEndCommandBuffer (-> %d)", r);

   VkSubmitInfo si = {
      .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
      .commandBufferCount = 1,
      .pCommandBuffers = &cmd,
   };
   r = D(vkQueueSubmit)(queue, 1, &si, VK_NULL_HANDLE);
   CHECK(r == VK_SUCCESS, "vkQueueSubmit (-> %d)", r);
   r = D(vkQueueWaitIdle)(queue);
   CHECK(r == VK_SUCCESS, "vkQueueWaitIdle (-> %d)", r);

   /* ----------------------------------------------------------------- result */
   void *mapped;
   D(vkMapMemory)(dev, buf_mem, 0, VK_WHOLE_SIZE, 0, &mapped);
   uint8_t *px = (uint8_t *) mapped;
   size_t centre = ((HEIGHT / 2) * WIDTH + (WIDTH / 2)) * 4;
   uint8_t R = px[centre + 0], G = px[centre + 1], B = px[centre + 2],
           A = px[centre + 3];

   printf("\ncentre pixel: rgba(%u,%u,%u,%u)   corner: rgba(%u,%u,%u,%u)\n",
          R, G, B, A, px[0], px[1], px[2], px[3]);
   CHECK(G == 255 && R == 0 && B == 0,
         "mesh triangle rasterised (expected opaque green)");

   if (G == 255 && R == 0 && B == 0)
      printf("\nRESULT: MESH-OK  pipeline created, dispatched, rasterised\n");
   else if (R == 0 && G == 0 && B == 0)
      printf("\nRESULT: MESH-NO-OUTPUT  pipeline ok, draw produced nothing "
             "(AQE dispatch did not run the shader)\n");
   else
      printf("\nRESULT: MESH-WRONG-COLOUR  draw ran but the colour path is "
             "wrong\n");

   return fails ? 1 : 0;
}
