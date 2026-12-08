/*
 * copyind-smoke - does VK_KHR_copy_memory_indirect actually copy?
 *
 * This extension is advertised unconditionally: unlike coopmat, barycentric,
 * mesh and task, there is no TU_ environment gate in front of it, so every
 * application sees it.  It lowers to a compute dispatch that the driver builds
 * itself, which means the failure mode is not an API error but wrong bytes.
 *
 * So: fill a source buffer with a position-dependent pattern, poison the
 * destination, issue four indirect copies described by commands in a third
 * buffer, and compare every byte.  A no-op dispatch, a stride read wrongly, or
 * a shader that copies from the command buffer instead of from srcAddress all
 * show up as a named mismatch.
 *
 *   VK_INDIRECT_STRIDE  overrides the command stride (default = sizeof(one cmd))
 *   VK_INDIRECT_COUNT   overrides the copy count  (default 4)
 *
 * Entry points come from .symtab plus the dlopen load bias, because turnip
 * exports nothing usable through .dynsym; same approach as the other harnesses.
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

/* Spelled from mesa's own include/vulkan/vulkan_core.h, whose layout is the
 * ABI this driver is compiled against.  The Android NDK headers predate the
 * extension and only carry the NV variant, so building against them silently
 * produced a struct with the right name and the wrong shape.
 */
typedef struct {
   VkDeviceAddress srcAddress;
   VkDeviceAddress dstAddress;
   VkDeviceSize size;
} Cmd;

typedef struct {
   VkDeviceAddress address;
   VkDeviceSize size;
   VkDeviceSize stride;
} StridedRange;

typedef struct {
   VkStructureType sType;
   const void *pNext;
   VkFlags srcCopyFlags;
   VkFlags dstCopyFlags;
   uint32_t copyCount;
   StridedRange copyAddressRange;
} IndirectInfo;

typedef void (VKAPI_PTR *PFN_CmdCopyMemoryIndirectKHR)(
   VkCommandBuffer, const IndirectInfo *);

#define SRC_SZ 4096
#define DST_SZ 4096
#define MAX_CMDS 8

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
static VkInstance inst;
static VkDevice dev;

#define D(name) ({                                                             \
   void *p = gdpa ? gdpa(dev, #name) : NULL;                                    \
   if (!p && gipa)                                                             \
      p = gipa(inst, #name);                                                   \
   p;                                                                          \
})

static int
has_extension(const VkExtensionProperties *props, uint32_t count,
              const char *name)
{
   for (uint32_t i = 0; i < count; i++)
      if (strcmp(props[i].extensionName, name) == 0)
         return 1;
   return 0;
}

int
main(int argc, char **argv)
{
   setvbuf(stdout, NULL, _IONBF, 0);

   const char *drv =
      argc > 1 ? argv[1] : "/data/local/tmp/turnip/libvulkan_freedreno.so";
   want_path = drv;

   const unsigned n_cmds =
      getenv("VK_INDIRECT_COUNT") ? atoi(getenv("VK_INDIRECT_COUNT")) : 4;
   const unsigned stride = getenv("VK_INDIRECT_STRIDE")
                              ? atoi(getenv("VK_INDIRECT_STRIDE"))
                              : sizeof(Cmd);

   printf("copyind_smoke: %s  [%u copies, stride %u]\n", drv, n_cmds, stride);
   if (n_cmds > MAX_CMDS) {
      printf("count too large\n");
      return 2;
   }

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
      printf("no vk_icdGetInstanceProcAddr in .symtab (stripped --strip-all?)\n");
      return 2;
   }

   PFN_vkCreateInstance create_instance =
      (PFN_vkCreateInstance) gipa(NULL, "vkCreateInstance");

   VkApplicationInfo app = {
      .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
      .apiVersion = VK_API_VERSION_1_3,
   };
   VkInstanceCreateInfo ici = {
      .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
      .pApplicationInfo = &app,
   };
   VkResult r = create_instance(&ici, NULL, &inst);
   CHECK(r == VK_SUCCESS, "vkCreateInstance -> %d", r);
   if (r != VK_SUCCESS)
      return 1;

   PFN_vkEnumeratePhysicalDevices enum_phys =
      (PFN_vkEnumeratePhysicalDevices) gipa(inst, "vkEnumeratePhysicalDevices");
   uint32_t np = 0;
   enum_phys(inst, &np, NULL);
   VkPhysicalDevice *physv = calloc(np, sizeof(*physv));
   enum_phys(inst, &np, physv);
   VkPhysicalDevice phys = physv[0];

   PFN_vkGetPhysicalDeviceProperties get_props =
      (PFN_vkGetPhysicalDeviceProperties)
         gipa(inst, "vkGetPhysicalDeviceProperties");
   PFN_vkEnumerateDeviceExtensionProperties enum_dev_ext =
      (PFN_vkEnumerateDeviceExtensionProperties)
         gipa(inst, "vkEnumerateDeviceExtensionProperties");
   VkPhysicalDeviceProperties props;
   get_props(phys, &props);
   printf("device: %s\n", props.deviceName);

   uint32_t nd = 0;
   enum_dev_ext(phys, NULL, &nd, NULL);
   VkExtensionProperties *dexts = calloc(nd, sizeof(*dexts));
   enum_dev_ext(phys, NULL, &nd, dexts);

   const int have = has_extension(dexts, nd, "VK_KHR_copy_memory_indirect");
   CHECK(have, "VK_KHR_copy_memory_indirect advertised");
   if (!have) {
      printf("\nRESULT: NO-EXTENSION\n");
      return 1;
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
      if (qfs[i].queueFlags & (VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT)) {
         qfam = i;
         break;
      }
   }
   CHECK(qfam != UINT32_MAX, "queue family found");

   const float prio = 1.0f;
   VkDeviceQueueCreateInfo qci = {
      .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
      .queueFamilyIndex = qfam,
      .queueCount = 1,
      .pQueuePriorities = &prio,
   };

   /* The feature struct, spelled by hand because the headers predate it. */
   struct {
      VkStructureType sType;
      void *pNext;
      VkBool32 indirectMemoryCopy;
      VkBool32 indirectMemoryToImageCopy;
   } feat = {
      .sType = (VkStructureType) 1000549000, /* PHYSICAL_DEVICE_COPY_MEMORY_INDIRECT_FEATURES_KHR */
      .pNext = NULL,
      .indirectMemoryCopy = VK_TRUE,
      .indirectMemoryToImageCopy = VK_FALSE,
   };

   const char *dev_exts[] = { "VK_KHR_copy_memory_indirect" };
   VkDeviceCreateInfo dci = {
      .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .pNext = &feat,
      .queueCreateInfoCount = 1,
      .pQueueCreateInfos = &qci,
      .enabledExtensionCount = 1,
      .ppEnabledExtensionNames = dev_exts,
   };
   PFN_vkCreateDevice create_device =
      (PFN_vkCreateDevice) gipa(inst, "vkCreateDevice");
   r = create_device(phys, &dci, NULL, &dev);
   CHECK(r == VK_SUCCESS, "vkCreateDevice with indirectMemoryCopy -> %d", r);
   if (r != VK_SUCCESS) {
      printf("\nRESULT: DEVICE-FAILED %d\n", r);
      return 1;
   }

   PFN_vkGetDeviceQueue get_queue = (PFN_vkGetDeviceQueue) D(vkGetDeviceQueue);
   VkQueue queue;
   get_queue(dev, qfam, 0, &queue);

   PFN_vkCreateBuffer create_buf = (PFN_vkCreateBuffer) D(vkCreateBuffer);
   PFN_vkGetBufferMemoryRequirements get_req =
      (PFN_vkGetBufferMemoryRequirements) D(vkGetBufferMemoryRequirements);
   PFN_vkAllocateMemory alloc = (PFN_vkAllocateMemory) D(vkAllocateMemory);
   PFN_vkBindBufferMemory bind = (PFN_vkBindBufferMemory) D(vkBindBufferMemory);
   PFN_vkMapMemory map_mem = (PFN_vkMapMemory) D(vkMapMemory);

   PFN_vkGetPhysicalDeviceMemoryProperties get_mp =
      (PFN_vkGetPhysicalDeviceMemoryProperties)
         gipa(inst, "vkGetPhysicalDeviceMemoryProperties");
   VkPhysicalDeviceMemoryProperties mp;
   get_mp(phys, &mp);

   const VkDeviceSize cmd_sz = (VkDeviceSize) stride * MAX_CMDS;
   struct { VkBuffer buf; VkDeviceMemory mem; void *map; VkDeviceSize size; }
      b[3] = {
         { 0, 0, NULL, SRC_SZ },      /* src   */
         { 0, 0, NULL, DST_SZ },      /* dst   */
         { 0, 0, NULL, cmd_sz },      /* cmds  */
      };

   for (unsigned i = 0; i < 3; i++) {
      VkBufferCreateInfo bci = {
         .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
         .size = b[i].size,
         .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                  VK_BUFFER_USAGE_TRANSFER_DST_BIT,
         .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
      };
      r = create_buf(dev, &bci, NULL, &b[i].buf);
      CHECK(r == VK_SUCCESS, "vkCreateBuffer(%u, %llu) -> %d", i,
            (unsigned long long) b[i].size, r);

      VkMemoryRequirements mr;
      get_req(dev, b[i].buf, &mr);
      uint32_t mt = UINT32_MAX;
      for (uint32_t k = 0; k < mp.memoryTypeCount; k++) {
         if ((mr.memoryTypeBits & (1u << k)) &&
             (mp.memoryTypes[k].propertyFlags &
              VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT))
            mt = k;
      }
      VkMemoryAllocateInfo mai = {
         .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
         .allocationSize = mr.size,
         .memoryTypeIndex = mt,
      };
      r = alloc(dev, &mai, NULL, &b[i].mem);
      CHECK(r == VK_SUCCESS, "vkAllocateMemory(%u) -> %d", i, r);
      bind(dev, b[i].buf, b[i].mem, 0);
      r = map_mem(dev, b[i].mem, 0, VK_WHOLE_SIZE, 0, &b[i].map);
      CHECK(r == VK_SUCCESS, "vkMapMemory(%u) -> %d", i, r);
   }

   PFN_vkGetBufferDeviceAddress get_bda =
      (PFN_vkGetBufferDeviceAddress) D(vkGetBufferDeviceAddress);

   VkBufferDeviceAddressInfo bdai = {
      .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO,
   };
   VkDeviceAddress addr[3];
   for (unsigned i = 0; i < 3; i++) {
      bdai.buffer = b[i].buf;
      addr[i] = get_bda(dev, &bdai);
   }
   CHECK(addr[0] && addr[1] && addr[2], "buffer device addresses (%llx %llx %llx)",
         (unsigned long long) addr[0], (unsigned long long) addr[1],
         (unsigned long long) addr[2]);

   /* Pattern and poison. */
   uint8_t *src = b[0].map, *dst = b[1].map;
   for (unsigned i = 0; i < SRC_SZ; i++)
      src[i] = (uint8_t) (i * 7 + 3);
   memset(dst, 0xAA, DST_SZ);

   /* Commands: four chunks, each a distinct size, so a stride or count error
    * cannot coincidentally look right.
    */
   static const unsigned chunk[MAX_CMDS] = { 64, 128, 256, 512, 32, 96, 192, 384 };
   uint8_t *cmds = b[2].map;
   memset(cmds, 0, cmd_sz);
   unsigned off = 0;
   for (unsigned i = 0; i < n_cmds; i++) {
      Cmd *c = (Cmd *) (cmds + (size_t) i * stride);
      c->srcAddress = addr[0] + off;
      c->dstAddress = addr[1] + off;
      c->size = chunk[i % 8];
      off += chunk[i % 8];
   }

   /* ------------------------------------------------------------- dispatch */
   PFN_vkCreateCommandPool create_pool = (PFN_vkCreateCommandPool) D(vkCreateCommandPool);
   PFN_vkAllocateCommandBuffers alloc_cb = (PFN_vkAllocateCommandBuffers) D(vkAllocateCommandBuffers);
   PFN_vkBeginCommandBuffer begin_cb = (PFN_vkBeginCommandBuffer) D(vkBeginCommandBuffer);
   PFN_vkEndCommandBuffer end_cb = (PFN_vkEndCommandBuffer) D(vkEndCommandBuffer);
   PFN_vkCmdPipelineBarrier barrier = (PFN_vkCmdPipelineBarrier) D(vkCmdPipelineBarrier);
   PFN_vkQueueSubmit submit = (PFN_vkQueueSubmit) D(vkQueueSubmit);
   PFN_vkQueueWaitIdle idle = (PFN_vkQueueWaitIdle) D(vkQueueWaitIdle);

   PFN_CmdCopyMemoryIndirectKHR copy_ind =
      (PFN_CmdCopyMemoryIndirectKHR) D(vkCmdCopyMemoryIndirectKHR);
   CHECK(copy_ind != NULL, "vkCmdCopyMemoryIndirectKHR resolved");
   if (!copy_ind) {
      printf("\nRESULT: NO-ENTRYPOINT\n");
      return 1;
   }

   VkCommandPoolCreateInfo cpci = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
      .queueFamilyIndex = qfam,
   };
   VkCommandPool pool;
   create_pool(dev, &cpci, NULL, &pool);
   VkCommandBufferAllocateInfo cbai = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
      .commandPool = pool,
      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
      .commandBufferCount = 1,
   };
   VkCommandBuffer cmd;
   alloc_cb(dev, &cbai, &cmd);

   VkCommandBufferBeginInfo cbbi = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
      .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
   };
   begin_cb(cmd, &cbbi);

   VkMemoryBarrier mb = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_HOST_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
   };
   barrier(cmd, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
           1, &mb, 0, NULL, 0, NULL);

   IndirectInfo info = {
      .sType = (VkStructureType) 1000549002, /* COPY_MEMORY_INDIRECT_INFO_KHR */
      .pNext = NULL,
      .srcCopyFlags = 0,
      .dstCopyFlags = 0,
      .copyCount = n_cmds,
      .copyAddressRange = {
         .address = addr[2],
         .size = cmd_sz,
         .stride = stride,
      },
   };
   copy_ind(cmd, &info);

   VkMemoryBarrier mb2 = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
   };
   barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0,
           1, &mb2, 0, NULL, 0, NULL);
   end_cb(cmd);

   VkSubmitInfo si = {
      .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
      .commandBufferCount = 1,
      .pCommandBuffers = &cmd,
   };
   r = submit(queue, 1, &si, VK_NULL_HANDLE);
   CHECK(r == VK_SUCCESS, "vkQueueSubmit -> %d", r);
   r = idle(queue);
   CHECK(r == VK_SUCCESS, "vkQueueWaitIdle -> %d", r);

   /* ---------------------------------------------------------------- verify */
   int bad = 0, first = -1;
   for (unsigned i = 0; i < off; i++) {
      if (dst[i] != src[i]) {
         if (first < 0)
            first = (int) i;
         bad++;
      }
   }
   int untouched = 0;
   for (unsigned i = off; i < DST_SZ; i++)
      if (dst[i] == 0xAA)
         untouched++;

   printf("  copied %u bytes in %u commands; %d wrong\n", off, n_cmds, bad);
   if (bad)
      printf("  first wrong byte %d: got 0x%02x want 0x%02x\n", first,
             dst[first], src[first]);
   CHECK(bad == 0, "every copied byte matches");
   CHECK((unsigned) untouched == (unsigned) (DST_SZ - off),
         "nothing outside the described ranges was written (%d bytes intact)",
         untouched);

   if (bad == 0)
      printf("\nRESULT: COPYINDIRECT-OK  %u indirect copies are byte-exact\n",
             n_cmds);
   else
      printf("\nRESULT: COPYINDIRECT-MISMATCH  %d of %u bytes wrong\n", bad,
             off);
   return bad == 0 ? 0 : 1;
}
