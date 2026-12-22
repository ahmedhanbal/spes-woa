/* Vulkan test for the Turnip driver on SpesGpuW: device info, a GPU buffer fill read back by the CPU, and a window that cycles
 * clear colours. Output goes to stdout and to vktest.log next to the program. Exit code 0 = all passed.
 *   vktest           everything
 *   vktest nowindow  without the window part (works over SSH) */
#define VK_USE_PLATFORM_WIN32_KHR
#define VK_NO_PROTOTYPES
#include <windows.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <vulkan/vulkan.h>

static FILE *logf_;
static PFN_vkGetInstanceProcAddr gipa;
static VkInstance inst;
static VkPhysicalDevice pd;
static VkDevice dev;
static VkQueue queue;
static VkCommandPool pool;

static void say(const char *f, ...)
{
   va_list a;
   va_start(a, f); vprintf(f, a); va_end(a);
   fflush(stdout);
   if (logf_) { va_start(a, f); vfprintf(logf_, f, a); va_end(a); fflush(logf_); }
}

#define I(n) PFN_##n n = (PFN_##n)gipa(inst, #n)
#define CHECK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { say("FAIL %s: %d (line %d)\n", #x, r_, __LINE__); return 1; } } while (0)

static int make_device(void)
{
   const char *ie[] = { "VK_KHR_surface", "VK_KHR_win32_surface" };
   const char *de[] = { "VK_KHR_swapchain" };
   VkApplicationInfo ai = { VK_STRUCTURE_TYPE_APPLICATION_INFO, 0, "vktest", 1, 0, 0, VK_API_VERSION_1_1 };
   VkInstanceCreateInfo ci = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, 0, 0, &ai, 0, 0, 2, ie };
   PFN_vkCreateInstance create = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
   uint32_t n = 8, i;
   VkPhysicalDevice all[8];

   CHECK(create(&ci, NULL, &inst));
   I(vkEnumeratePhysicalDevices); I(vkGetPhysicalDeviceProperties); I(vkCreateDevice); I(vkGetDeviceQueue); I(vkCreateCommandPool);
   I(vkGetPhysicalDeviceMemoryProperties);
   VkResult r = vkEnumeratePhysicalDevices(inst, &n, all);
   if (r < 0 || n == 0) { say("FAIL no Vulkan device (%d)\n", r); return 1; }
   for (i = 0; i < n; i++) {
      VkPhysicalDeviceProperties p;
      vkGetPhysicalDeviceProperties(all[i], &p);
      say("device %u: %s, Vulkan %u.%u.%u, vendor %04x\n", i, p.deviceName, VK_API_VERSION_MAJOR(p.apiVersion),
          VK_API_VERSION_MINOR(p.apiVersion), VK_API_VERSION_PATCH(p.apiVersion), p.vendorID);
      if (p.vendorID == 0x5143 && !pd) pd = all[i];
   }
   if (!pd) { say("FAIL no Adreno device\n"); return 1; }
   VkPhysicalDeviceMemoryProperties mp;
   vkGetPhysicalDeviceMemoryProperties(pd, &mp);
   for (i = 0; i < mp.memoryTypeCount; i++) say("  memory type %u: flags %x\n", i, mp.memoryTypes[i].propertyFlags);
   say("  heap 0: %llu MB\n", (unsigned long long)mp.memoryHeaps[0].size >> 20);

   float prio = 1;
   VkDeviceQueueCreateInfo q = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, 0, 0, 0, 1, &prio };
   VkDeviceCreateInfo dc = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, 0, 0, 1, &q, 0, 0, 1, de };
   CHECK(vkCreateDevice(pd, &dc, NULL, &dev));
   vkGetDeviceQueue(dev, 0, 0, &queue);
   VkCommandPoolCreateInfo pc = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, 0, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, 0 };
   CHECK(vkCreateCommandPool(dev, &pc, NULL, &pool));
   say("PASS device\n");
   return 0;
}

static int fill_test(void)
{
   I(vkCreateBuffer); I(vkGetBufferMemoryRequirements); I(vkAllocateMemory); I(vkBindBufferMemory); I(vkMapMemory);
   I(vkAllocateCommandBuffers); I(vkBeginCommandBuffer); I(vkCmdFillBuffer); I(vkEndCommandBuffer); I(vkQueueSubmit);
   I(vkCreateFence); I(vkWaitForFences); I(vkGetFenceStatus);
   const uint32_t size = 1 << 20;
   VkBufferCreateInfo bc = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, 0, 0, size, VK_BUFFER_USAGE_TRANSFER_DST_BIT };
   VkBuffer b; VkMemoryRequirements mr; VkDeviceMemory m; uint32_t *p, i, bad = 0;
   CHECK(vkCreateBuffer(dev, &bc, NULL, &b));
   vkGetBufferMemoryRequirements(dev, b, &mr);
   VkMemoryAllocateInfo ma = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, 0, mr.size, 0 };
   CHECK(vkAllocateMemory(dev, &ma, NULL, &m));
   CHECK(vkBindBufferMemory(dev, b, m, 0));
   CHECK(vkMapMemory(dev, m, 0, VK_WHOLE_SIZE, 0, (void **)&p));
   memset(p, 0, size);

   VkCommandBuffer cb;
   VkCommandBufferAllocateInfo ca = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, 0, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
   VkCommandBufferBeginInfo cbi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
   CHECK(vkAllocateCommandBuffers(dev, &ca, &cb));
   CHECK(vkBeginCommandBuffer(cb, &cbi));
   vkCmdFillBuffer(cb, b, 0, size, 0x5be5610a);
   CHECK(vkEndCommandBuffer(cb));
   VkFence f;
   VkFenceCreateInfo fc = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
   CHECK(vkCreateFence(dev, &fc, NULL, &f));
   if (vkGetFenceStatus(dev, f) != VK_NOT_READY) { say("FAIL new fence is not NOT_READY\n"); return 1; }
   if (vkWaitForFences(dev, 1, &f, VK_TRUE, 20000000) != VK_TIMEOUT) { say("FAIL wait on an unsubmitted fence\n"); return 1; }
   VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, 0, 0, 0, 0, 1, &cb };
   CHECK(vkQueueSubmit(queue, 1, &si, f));
   CHECK(vkWaitForFences(dev, 1, &f, VK_TRUE, 3000000000ull));
   for (i = 0; i < size / 4; i++) bad += p[i] != 0x5be5610a;
   say("%s buffer fill: %u of %u words wrong\n", bad ? "FAIL" : "PASS", bad, size / 4);
   return bad != 0;
}

static int window_test(void)
{
   enum { FRAMES = 180 };
   I(vkCreateWin32SurfaceKHR); I(vkGetPhysicalDeviceSurfaceCapabilitiesKHR); I(vkCreateSwapchainKHR); I(vkGetSwapchainImagesKHR);
   I(vkAcquireNextImageKHR); I(vkQueuePresentKHR); I(vkCreateSemaphore); I(vkCreateFence); I(vkWaitForFences); I(vkResetFences);
   I(vkAllocateCommandBuffers); I(vkBeginCommandBuffer); I(vkEndCommandBuffer); I(vkCmdPipelineBarrier); I(vkCmdClearColorImage);
   I(vkQueueSubmit); I(vkDeviceWaitIdle); I(vkGetPhysicalDeviceSurfaceSupportKHR);
   HWND w = CreateWindowA("STATIC", "vktest: the colour must change smoothly", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 40, 40, 600, 600,
                          NULL, NULL, GetModuleHandleA(NULL), NULL);
   if (!w) { say("FAIL CreateWindow\n"); return 1; }
   VkSurfaceKHR s; VkSurfaceCapabilitiesKHR cap; VkBool32 ok;
   VkWin32SurfaceCreateInfoKHR sc = { VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR, 0, 0, GetModuleHandleA(NULL), w };
   CHECK(vkCreateWin32SurfaceKHR(inst, &sc, NULL, &s));
   CHECK(vkGetPhysicalDeviceSurfaceSupportKHR(pd, 0, s, &ok));
   CHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(pd, s, &cap));
   VkSwapchainCreateInfoKHR ci = { VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, 0, 0, s, 3, VK_FORMAT_B8G8R8A8_UNORM,
      VK_COLOR_SPACE_SRGB_NONLINEAR_KHR, cap.currentExtent, 1, VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, 0,
      VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR, VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, VK_PRESENT_MODE_FIFO_KHR, VK_TRUE };
   VkSwapchainKHR ch; VkImage img[8]; uint32_t n = 8, i;
   CHECK(vkCreateSwapchainKHR(dev, &ci, NULL, &ch));
   CHECK(vkGetSwapchainImagesKHR(dev, ch, &n, img));
   VkSemaphore acq, done; VkFence f; VkCommandBuffer cb;
   VkSemaphoreCreateInfo se = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
   VkFenceCreateInfo fc = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
   VkCommandBufferAllocateInfo ca = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, 0, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
   CHECK(vkCreateSemaphore(dev, &se, NULL, &acq)); CHECK(vkCreateSemaphore(dev, &se, NULL, &done));
   CHECK(vkCreateFence(dev, &fc, NULL, &f)); CHECK(vkAllocateCommandBuffers(dev, &ca, &cb));
   LARGE_INTEGER q, t0, t1;
   QueryPerformanceFrequency(&q); QueryPerformanceCounter(&t0);
   for (i = 0; i < FRAMES; i++) {
      MSG msg; uint32_t k;
      while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageA(&msg); }
      CHECK(vkAcquireNextImageKHR(dev, ch, 1000000000, acq, VK_NULL_HANDLE, &k));
      VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
      VkImageSubresourceRange rg = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
      VkImageMemoryBarrier b1 = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, 0, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
         VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img[k], rg };
      VkImageMemoryBarrier b2 = b1;
      b2.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; b2.dstAccessMask = 0;
      b2.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; b2.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
      VkClearColorValue c = { { i / (float)FRAMES, 0.3f, 1 - i / (float)FRAMES, 1 } };
      CHECK(vkBeginCommandBuffer(cb, &bi));
      vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, 0, 0, 0, 1, &b1);
      vkCmdClearColorImage(cb, img[k], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &c, 1, &rg);
      vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, 0, 0, 0, 1, &b2);
      CHECK(vkEndCommandBuffer(cb));
      VkPipelineStageFlags st = VK_PIPELINE_STAGE_TRANSFER_BIT;
      VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, 0, 1, &acq, &st, 1, &cb, 1, &done };
      CHECK(vkQueueSubmit(queue, 1, &si, f));
      VkPresentInfoKHR pi = { VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, 0, 1, &done, 1, &ch, &k };
      CHECK(vkQueuePresentKHR(queue, &pi));
      CHECK(vkWaitForFences(dev, 1, &f, VK_TRUE, 3000000000ull));
      CHECK(vkResetFences(dev, 1, &f));
   }
   QueryPerformanceCounter(&t1);
   vkDeviceWaitIdle(dev);
   say("PASS window: %d frames, %.1f fps\n", FRAMES, FRAMES * (double)q.QuadPart / (double)(t1.QuadPart - t0.QuadPart));
   DestroyWindow(w);
   return 0;
}

int main(int argc, char **argv)
{
   logf_ = fopen("vktest.log", "w");
   HMODULE vk = LoadLibraryA("vulkan-1.dll");
   if (!vk) { say("FAIL vulkan-1.dll not found (%lu)\n", GetLastError()); return 1; }
   gipa = (PFN_vkGetInstanceProcAddr)(void *)GetProcAddress(vk, "vkGetInstanceProcAddr");
   if (make_device() || fill_test()) return 1;
   if (argc < 2 || strcmp(argv[1], "nowindow") != 0)
      if (window_test()) return 1;
   say("all passed\n");
   return 0;
}
