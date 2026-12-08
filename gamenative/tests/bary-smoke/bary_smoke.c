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
 * Run with TU_BARYCENTRIC=1, or the extension is not advertised:
 *   TU_BARYCENTRIC=1 ./bary_smoke /data/local/tmp/turnip/libvulkan_freedreno.so
 *   TU_BARYCENTRIC=1 BARY_PERSP=0 ./bary_smoke <driver.so>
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

   printf("bary_smoke: %s  [%dx%d, %s]\n", drv, W, H,
          control       ? "control: constant colour"
          : pervertex   ? "per-vertex input"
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

   /* --------------------------------------------------------------- device */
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
   const char *dev_exts[] = { "VK_KHR_fragment_shader_barycentric" };
   VkDeviceCreateInfo dci = {
      .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .pNext = &bary_feat,
      .queueCreateInfoCount = 1,
      .pQueueCreateInfos = &qci,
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
      .samples = VK_SAMPLE_COUNT_1_BIT,
      .tiling = VK_IMAGE_TILING_OPTIMAL,
      .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
               VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
   };
   VkImage img;
   r = create_image(dev, &img_ci, NULL, &img);
   CHECK(r == VK_SUCCESS, "vkCreateImage (%dx%d) -> %d", W, H, r);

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

   /* Read-back buffer. */
   PFN_vkCreateBuffer create_buf = (PFN_vkCreateBuffer) D(vkCreateBuffer);
   PFN_vkGetBufferMemoryRequirements get_buf_req =
      (PFN_vkGetBufferMemoryRequirements) D(vkGetBufferMemoryRequirements);
   PFN_vkBindBufferMemory bind_buf =
      (PFN_vkBindBufferMemory) D(vkBindBufferMemory);

   const VkDeviceSize buf_size = (VkDeviceSize) W * H * 16;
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
      .samples = VK_SAMPLE_COUNT_1_BIT,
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
      control     ? bary_frag_const_spv
      : pervertex ? bary_frag_pervertex_spv
                  : (persp ? bary_frag_persp_spv : bary_frag_nopersp_spv);
   const uint32_t frag_len =
      control     ? BARY_FRAG_CONST_SPV_LEN
      : pervertex ? BARY_FRAG_PERVERTEX_SPV_LEN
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
         control   ? "constant"
         : pervertex ? "PerVertexKHR"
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
               VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &to_src);

   VkBufferImageCopy bic = {
      .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
      .imageExtent = { W, H, 1 },
   };
   cmd_copy(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rbuf, 1, &bic);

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
