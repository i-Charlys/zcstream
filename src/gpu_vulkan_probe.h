/*
 * gpu_vulkan_probe.h - Header-only Zero-SDK Vulkan Compute Device Probe
 *
 * Dynamically probes Vulkan compute devices using only standard C11 headers and
 * OS dynamic loader (vulkan-1.dll on Windows, libvulkan.so.1 / libvulkan.1.dylib /
 * libMoltenVK.dylib on Linux/macOS). Compiles cleanly with zero Vulkan SDK
 * headers installed on x86_64, ARM64, and RISC-V 64.
 */
#ifndef GPU_VULKAN_PROBE_H
#define GPU_VULKAN_PROBE_H

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
  uint32_t vendor_id;
  uint32_t device_id;
  uint32_t device_type;
  uint32_t api_version;
  uint32_t compute_queue_families;
  char vendor_name[32];
  char device_name[256];
} zc_vk_device_info_t;

static inline const char *zc_gpu_vendor_name(uint32_t vendor_id) {
  switch (vendor_id) {
    case 0x10DEU: return "NVIDIA";
    case 0x1002U: return "AMD";
    case 0x8086U: return "Intel";
    case 0x5143U:
    case 0x4D4F4351U: return "Qualcomm";
    case 0x13B5U: return "ARM";
    case 0x106BU: return "Apple";
    case 0x1414U: return "Microsoft WARP";
    default: return "Unknown";
  }
}

#if defined(_WIN32) && !defined(_WIN64) && !defined(__x86_64__) && !defined(_M_X64) && \
    !defined(__aarch64__) && !defined(_M_ARM64)
#define ZC_VKAPI_CALL __stdcall
#else
#define ZC_VKAPI_CALL
#endif

typedef struct ZcVkInstance_T *ZcVkInstance;
typedef struct ZcVkPhysicalDevice_T *ZcVkPhysicalDevice;
typedef void (ZC_VKAPI_CALL *PFN_zc_vkVoidFunction)(void);

typedef struct {
  int32_t sType; /* 0 = VK_STRUCTURE_TYPE_APPLICATION_INFO */
  const void *pNext;
  const char *pApplicationName;
  uint32_t applicationVersion;
  const char *pEngineName;
  uint32_t engineVersion;
  uint32_t apiVersion;
} zc_vk_app_info_t;

typedef struct {
  int32_t sType; /* 1 = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO */
  const void *pNext;
  uint32_t flags;
  const zc_vk_app_info_t *pApplicationInfo;
  uint32_t enabledLayerCount;
  const char *const *ppEnabledLayerNames;
  uint32_t enabledExtensionCount;
  const char *const *ppEnabledExtensionNames;
} zc_vk_instance_create_info_t;

typedef union {
  struct {
    uint32_t apiVersion;
    uint32_t driverVersion;
    uint32_t vendorID;
    uint32_t deviceID;
    uint32_t deviceType;
    char deviceName[256];
    uint8_t pipelineCacheUUID[16];
  } head;
  uint64_t raw_align[128]; /* 1024B >= sizeof(VkPhysicalDeviceProperties) (824B) */
} zc_vk_phys_dev_props_t;

typedef struct {
  uint32_t queueFlags; /* 0x2 = VK_QUEUE_COMPUTE_BIT */
  uint32_t queueCount;
  uint32_t timestampValidBits;
  struct {
    uint32_t width;
    uint32_t height;
    uint32_t depth;
  } minImageTransferGranularity;
} zc_vk_queue_family_props_t;

typedef PFN_zc_vkVoidFunction (ZC_VKAPI_CALL *PFN_zc_vkGetInstanceProcAddr)(
    ZcVkInstance instance, const char *pName);
typedef int32_t (ZC_VKAPI_CALL *PFN_zc_vkCreateInstance)(
    const zc_vk_instance_create_info_t *pCreateInfo,
    const void *pAllocator, ZcVkInstance *pInstance);
typedef void (ZC_VKAPI_CALL *PFN_zc_vkDestroyInstance)(
    ZcVkInstance instance, const void *pAllocator);
typedef int32_t (ZC_VKAPI_CALL *PFN_zc_vkEnumeratePhysicalDevices)(
    ZcVkInstance instance, uint32_t *pPhysicalDeviceCount,
    ZcVkPhysicalDevice *pPhysicalDevices);
typedef void (ZC_VKAPI_CALL *PFN_zc_vkGetPhysicalDeviceProperties)(
    ZcVkPhysicalDevice physicalDevice, zc_vk_phys_dev_props_t *pProperties);
typedef void (ZC_VKAPI_CALL *PFN_zc_vkGetPhysicalDeviceQueueFamilyProperties)(
    ZcVkPhysicalDevice physicalDevice, uint32_t *pQueueFamilyPropertyCount,
    zc_vk_queue_family_props_t *pQueueFamilyProperties);

static inline uint32_t zc_vk_device_priority(const zc_vk_device_info_t *d) {
  uint32_t score = (d->compute_queue_families > 0U) ? 100U : 0U;
  switch (d->device_type) {
    case 2U: score += 40U; break; /* VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU */
    case 1U: score += 30U; break; /* VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU */
    case 3U: score += 20U; break; /* VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU */
    case 4U: score += 5U;  break; /* VK_PHYSICAL_DEVICE_TYPE_CPU */
    default: score += 10U; break;
  }
  return score;
}

static inline uint32_t zc_vk_probe_devices(zc_vk_device_info_t *out, uint32_t max_devs) {
  if (!out || max_devs == 0U) return 0U;

#ifdef _WIN32
  HMODULE vk_lib = LoadLibraryA("vulkan-1.dll");
  if (!vk_lib) return 0U;
  FARPROC raw_gipa = GetProcAddress(vk_lib, "vkGetInstanceProcAddr");
  PFN_zc_vkGetInstanceProcAddr p_gipa = NULL;
  if (raw_gipa) memcpy(&p_gipa, &raw_gipa, sizeof(p_gipa));
#else
  void *vk_lib = NULL;
#if defined(__APPLE__)
  const char *cands[] = { "libvulkan.1.dylib", "libvulkan.dylib", "libMoltenVK.dylib" };
#else
  const char *cands[] = { "libvulkan.so.1", "libvulkan.so" };
#endif
  for (size_t i = 0U; i < sizeof(cands) / sizeof(cands[0]); ++i) {
    vk_lib = dlopen(cands[i], RTLD_NOW | RTLD_LOCAL);
    if (vk_lib) break;
  }
  if (!vk_lib) return 0U;
  void *raw_gipa = dlsym(vk_lib, "vkGetInstanceProcAddr");
  PFN_zc_vkGetInstanceProcAddr p_gipa = NULL;
  if (raw_gipa) memcpy(&p_gipa, &raw_gipa, sizeof(p_gipa));
#endif

  if (!p_gipa) {
#ifdef _WIN32
    FreeLibrary(vk_lib);
#else
    dlclose(vk_lib);
#endif
    return 0U;
  }

  PFN_zc_vkVoidFunction fn_tmp = p_gipa(NULL, "vkCreateInstance");
  PFN_zc_vkCreateInstance p_create_inst = NULL;
  if (fn_tmp) memcpy(&p_create_inst, &fn_tmp, sizeof(p_create_inst));
  if (!p_create_inst) {
#ifdef _WIN32
    FreeLibrary(vk_lib);
#else
    dlclose(vk_lib);
#endif
    return 0U;
  }

  zc_vk_app_info_t app = {0};
  app.sType = 0; /* VK_STRUCTURE_TYPE_APPLICATION_INFO */
  app.pApplicationName = "zcstream";
  app.applicationVersion = 1U;
  app.pEngineName = "zcvid";
  app.engineVersion = 1U;
  app.apiVersion = (1U << 22) | (1U << 12); /* Vulkan 1.1 */

  zc_vk_instance_create_info_t ici = {0};
  ici.sType = 1; /* VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO */
  ici.pApplicationInfo = &app;

  ZcVkInstance inst = NULL;
  int32_t res = p_create_inst(&ici, NULL, &inst);
  if (res == -9) { /* VK_ERROR_INCOMPATIBLE_DRIVER (e.g. macOS MoltenVK portability) */
    const char *port_ext = "VK_KHR_portability_enumeration";
    ici.flags = 0x00000001U; /* VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR */
    ici.enabledExtensionCount = 1U;
    ici.ppEnabledExtensionNames = &port_ext;
    res = p_create_inst(&ici, NULL, &inst);
  }
  if (res != 0) {
    /* Fallback to Vulkan 1.0 API version */
    app.apiVersion = (1U << 22);
    ici.flags = 0U;
    ici.enabledExtensionCount = 0U;
    ici.ppEnabledExtensionNames = NULL;
    res = p_create_inst(&ici, NULL, &inst);
  }
  if (res != 0 || !inst) {
#ifdef _WIN32
    FreeLibrary(vk_lib);
#else
    dlclose(vk_lib);
#endif
    return 0U;
  }

  PFN_zc_vkDestroyInstance p_destroy_inst = NULL;
  PFN_zc_vkEnumeratePhysicalDevices p_enum_devs = NULL;
  PFN_zc_vkGetPhysicalDeviceProperties p_get_props = NULL;
  PFN_zc_vkGetPhysicalDeviceQueueFamilyProperties p_get_qf = NULL;

  fn_tmp = p_gipa(inst, "vkDestroyInstance");
  if (fn_tmp) memcpy(&p_destroy_inst, &fn_tmp, sizeof(p_destroy_inst));
  fn_tmp = p_gipa(inst, "vkEnumeratePhysicalDevices");
  if (fn_tmp) memcpy(&p_enum_devs, &fn_tmp, sizeof(p_enum_devs));
  fn_tmp = p_gipa(inst, "vkGetPhysicalDeviceProperties");
  if (fn_tmp) memcpy(&p_get_props, &fn_tmp, sizeof(p_get_props));
  fn_tmp = p_gipa(inst, "vkGetPhysicalDeviceQueueFamilyProperties");
  if (fn_tmp) memcpy(&p_get_qf, &fn_tmp, sizeof(p_get_qf));

  uint32_t written = 0U;
  if (p_enum_devs && p_get_props && p_get_qf) {
    uint32_t dev_count = 0U;
    if (p_enum_devs(inst, &dev_count, NULL) == 0 && dev_count > 0U) {
      enum { ZC_VK_MAX_PROBE = 16 };
      ZcVkPhysicalDevice phys[ZC_VK_MAX_PROBE];
      zc_vk_device_info_t found[ZC_VK_MAX_PROBE];
      uint32_t n_enum = (dev_count < (uint32_t)ZC_VK_MAX_PROBE) ? dev_count : (uint32_t)ZC_VK_MAX_PROBE;
      int32_t er = p_enum_devs(inst, &n_enum, phys);
      if (er == 0 || er == 5 /* VK_INCOMPLETE */) {
        for (uint32_t i = 0U; i < n_enum; ++i) {
          zc_vk_phys_dev_props_t props;
          memset(&props, 0, sizeof(props));
          p_get_props(phys[i], &props);

          uint32_t qf_count = 0U;
          uint32_t compute_q = 0U;
          p_get_qf(phys[i], &qf_count, NULL);
          if (qf_count > 0U) {
            zc_vk_queue_family_props_t qfs[32];
            uint32_t qf_n = (qf_count < 32U) ? qf_count : 32U;
            memset(qfs, 0, sizeof(qfs));
            p_get_qf(phys[i], &qf_n, qfs);
            for (uint32_t q = 0U; q < qf_n; ++q) {
              if ((qfs[q].queueFlags & 0x00000002U) != 0U && qfs[q].queueCount > 0U) {
                compute_q++;
              }
            }
          }

          memset(&found[i], 0, sizeof(found[i]));
          found[i].vendor_id = props.head.vendorID;
          found[i].device_id = props.head.deviceID;
          found[i].device_type = props.head.deviceType;
          found[i].api_version = props.head.apiVersion;
          found[i].compute_queue_families = compute_q;
          snprintf(found[i].vendor_name, sizeof(found[i].vendor_name), "%s",
                   zc_gpu_vendor_name(props.head.vendorID));
          memcpy(found[i].device_name, props.head.deviceName, sizeof(found[i].device_name) - 1U);
          found[i].device_name[sizeof(found[i].device_name) - 1U] = '\0';
        }

        /* Stable sort so discrete/integrated compute GPUs rank ahead of CPU rasterizers */
        for (uint32_t i = 1U; i < n_enum; ++i) {
          zc_vk_device_info_t key = found[i];
          uint32_t key_pri = zc_vk_device_priority(&key);
          uint32_t j = i;
          while (j > 0U && zc_vk_device_priority(&found[j - 1U]) < key_pri) {
            found[j] = found[j - 1U];
            --j;
          }
          found[j] = key;
        }

        written = (n_enum < max_devs) ? n_enum : max_devs;
        for (uint32_t i = 0U; i < written; ++i) {
          out[i] = found[i];
        }
      }
    }
  }

  if (p_destroy_inst) p_destroy_inst(inst, NULL);
#ifdef _WIN32
  FreeLibrary(vk_lib);
#else
  dlclose(vk_lib);
#endif
  return written;
}

#ifdef __cplusplus
}
#endif

#endif /* GPU_VULKAN_PROBE_H */
