#include "mocktail/graphics/vulkan_present_pacing.h"

#include <gtest/gtest.h>
#include <time.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace {

using mocktail::graphics::DevicePacingNegotiation;
using mocktail::graphics::ParsePresentPacingConfig;
using mocktail::graphics::PresentPacingConfig;
using mocktail::graphics::SwapchainPacingSetup;
using mocktail::graphics::VulkanPresentPacing;

std::uint64_t NowMonotonicNs() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<std::uint64_t>(ts.tv_sec) * 1000000000ULL +
         static_cast<std::uint64_t>(ts.tv_nsec);
}

bool HasExtension(const VkDeviceCreateInfo& info, const char* name) {
  for (std::uint32_t i = 0; i < info.enabledExtensionCount; ++i) {
    if (std::strcmp(info.ppEnabledExtensionNames[i], name) == 0) {
      return true;
    }
  }
  return false;
}

int CountExtensions(const VkDeviceCreateInfo& info, const char* name) {
  int count = 0;
  for (std::uint32_t i = 0; i < info.enabledExtensionCount; ++i) {
    if (std::strcmp(info.ppEnabledExtensionNames[i], name) == 0) {
      ++count;
    }
  }
  return count;
}

int CountStructs(const void* chain, VkStructureType sType) {
  int count = 0;
  const auto* cur = static_cast<const VkBaseInStructure*>(chain);
  while (cur != nullptr) {
    if (cur->sType == sType) {
      ++count;
    }
    cur = cur->pNext;
  }
  return count;
}

const void* FindStruct(const void* chain, VkStructureType sType) {
  const auto* cur = static_cast<const VkBaseInStructure*>(chain);
  while (cur != nullptr) {
    if (cur->sType == sType) {
      return cur;
    }
    cur = cur->pNext;
  }
  return nullptr;
}

struct MockVulkanEnv {
  std::vector<std::string> supported_extensions;
  bool present_id1_feat = false;
  bool present_wait1_feat = false;
  bool present_id2_feat = false;
  bool present_wait2_feat = false;
  bool present_timing_feat = false;
  bool anti_lag_feat = false;
  bool fifo_latest_ready_feat = false;

  bool surf_present_id2 = true;
  bool surf_present_wait2 = true;
  bool surf_present_timing = true;
  VkPresentStageFlagsEXT surf_stage_queries =
      VK_PRESENT_STAGE_QUEUE_OPERATIONS_END_BIT_EXT |
      VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT;

  VkResult wait2_result = VK_SUCCESS;
  VkResult wait1_result = VK_SUCCESS;
  std::vector<std::uint64_t> wait2_ids;
  std::vector<std::uint64_t> wait2_timeouts;
  std::vector<std::uint64_t> wait1_ids;

  struct AntiLagCall {
    VkAntiLagStageAMD stage;
    std::uint64_t frame_index;
  };
  std::vector<AntiLagCall> anti_lag_calls;

  bool nv_sleep_mode_called = false;
  std::vector<std::uint64_t> nv_sleep_values;
  std::vector<std::uint64_t> nv_wait_values;
  struct NvMarkerCall {
    VkLatencyMarkerNV marker;
    std::uint64_t present_id;
  };
  std::vector<NvMarkerCall> nv_markers;

  std::vector<std::uint64_t> presented_ids_v2;
  std::vector<std::uint64_t> presented_ids_v1;
  bool saw_timing_request = false;
  std::uint32_t timing_queue_size = 0;
  VkTimeDomainKHR timing_domain = VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR;
  std::int64_t scanout_domain_offset_ns = 0;
  std::int64_t queue_end_domain_offset_ns = 0;

  struct FakeTimingReport {
    std::uint64_t present_id = 0;
    std::uint64_t queue_end_ns = 0;
    std::uint64_t scanout_ns = 0;
  };
  std::vector<FakeTimingReport> pending_reports;
};

MockVulkanEnv* g_mock = nullptr;

VKAPI_ATTR VkResult VKAPI_CALL MockEnumerateDeviceExtensions(
    VkPhysicalDevice, const char*, std::uint32_t* count,
    VkExtensionProperties* props) {
  if (props == nullptr) {
    *count = static_cast<std::uint32_t>(g_mock->supported_extensions.size());
    return VK_SUCCESS;
  }
  const std::uint32_t n = std::min<std::uint32_t>(
      *count, static_cast<std::uint32_t>(g_mock->supported_extensions.size()));
  for (std::uint32_t i = 0; i < n; ++i) {
    std::memset(&props[i], 0, sizeof(props[i]));
    std::strncpy(props[i].extensionName,
                 g_mock->supported_extensions[i].c_str(),
                 sizeof(props[i].extensionName) - 1);
    props[i].specVersion = 1;
  }
  *count = n;
  return n < g_mock->supported_extensions.size() ? VK_INCOMPLETE : VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL MockGetPhysicalDeviceFeatures2(
    VkPhysicalDevice, VkPhysicalDeviceFeatures2* features2) {
  auto* cur = reinterpret_cast<VkBaseOutStructure*>(features2->pNext);
  while (cur != nullptr) {
    switch (cur->sType) {
      case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR:
        reinterpret_cast<VkPhysicalDevicePresentIdFeaturesKHR*>(cur)
            ->presentId = g_mock->present_id1_feat ? VK_TRUE : VK_FALSE;
        break;
      case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR:
        reinterpret_cast<VkPhysicalDevicePresentWaitFeaturesKHR*>(cur)
            ->presentWait = g_mock->present_wait1_feat ? VK_TRUE : VK_FALSE;
        break;
      case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_2_FEATURES_KHR:
        reinterpret_cast<VkPhysicalDevicePresentId2FeaturesKHR*>(cur)
            ->presentId2 = g_mock->present_id2_feat ? VK_TRUE : VK_FALSE;
        break;
      case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_2_FEATURES_KHR:
        reinterpret_cast<VkPhysicalDevicePresentWait2FeaturesKHR*>(cur)
            ->presentWait2 = g_mock->present_wait2_feat ? VK_TRUE : VK_FALSE;
        break;
      case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_TIMING_FEATURES_EXT:
        reinterpret_cast<VkPhysicalDevicePresentTimingFeaturesEXT*>(cur)
            ->presentTiming = g_mock->present_timing_feat ? VK_TRUE : VK_FALSE;
        break;
      case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ANTI_LAG_FEATURES_AMD:
        reinterpret_cast<VkPhysicalDeviceAntiLagFeaturesAMD*>(cur)->antiLag =
            g_mock->anti_lag_feat ? VK_TRUE : VK_FALSE;
        break;
      case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_MODE_FIFO_LATEST_READY_FEATURES_KHR:
        reinterpret_cast<
            VkPhysicalDevicePresentModeFifoLatestReadyFeaturesKHR*>(cur)
            ->presentModeFifoLatestReady =
            g_mock->fifo_latest_ready_feat ? VK_TRUE : VK_FALSE;
        break;
      default:
        break;
    }
    cur = cur->pNext;
  }
}

VKAPI_ATTR VkResult VKAPI_CALL MockGetSurfaceCapabilities2KHR(
    VkPhysicalDevice, const VkPhysicalDeviceSurfaceInfo2KHR*,
    VkSurfaceCapabilities2KHR* caps) {
  auto* cur = reinterpret_cast<VkBaseOutStructure*>(caps->pNext);
  while (cur != nullptr) {
    if (cur->sType == VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_PRESENT_ID_2_KHR) {
      reinterpret_cast<VkSurfaceCapabilitiesPresentId2KHR*>(cur)
          ->presentId2Supported = g_mock->surf_present_id2 ? VK_TRUE : VK_FALSE;
    } else if (cur->sType ==
               VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_PRESENT_WAIT_2_KHR) {
      reinterpret_cast<VkSurfaceCapabilitiesPresentWait2KHR*>(cur)
          ->presentWait2Supported =
          g_mock->surf_present_wait2 ? VK_TRUE : VK_FALSE;
    } else if (cur->sType ==
               VK_STRUCTURE_TYPE_PRESENT_TIMING_SURFACE_CAPABILITIES_EXT) {
      auto* tc = reinterpret_cast<VkPresentTimingSurfaceCapabilitiesEXT*>(cur);
      tc->presentTimingSupported =
          g_mock->surf_present_timing ? VK_TRUE : VK_FALSE;
      tc->presentStageQueries = g_mock->surf_stage_queries;
    }
    cur = cur->pNext;
  }
  return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL MockWaitForPresentKHR(
    VkDevice, VkSwapchainKHR, std::uint64_t present_id, std::uint64_t) {
  g_mock->wait1_ids.push_back(present_id);
  return g_mock->wait1_result;
}

VKAPI_ATTR VkResult VKAPI_CALL MockWaitForPresent2KHR(
    VkDevice, VkSwapchainKHR, const VkPresentWait2InfoKHR* info) {
  g_mock->wait2_ids.push_back(info->presentId);
  g_mock->wait2_timeouts.push_back(info->timeout);
  return g_mock->wait2_result;
}

VKAPI_ATTR void VKAPI_CALL MockAntiLagUpdateAMD(
    VkDevice, const VkAntiLagDataAMD* data) {
  if (data != nullptr && data->pPresentationInfo != nullptr) {
    g_mock->anti_lag_calls.push_back(
        {data->pPresentationInfo->stage, data->pPresentationInfo->frameIndex});
  }
}

VKAPI_ATTR VkResult VKAPI_CALL MockSetLatencySleepModeNV(
    VkDevice, VkSwapchainKHR, const VkLatencySleepModeInfoNV* info) {
  if (info != nullptr && info->lowLatencyMode == VK_TRUE) {
    g_mock->nv_sleep_mode_called = true;
  }
  return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL MockLatencySleepNV(
    VkDevice, VkSwapchainKHR, const VkLatencySleepInfoNV* info) {
  if (info != nullptr) {
    g_mock->nv_sleep_values.push_back(info->value);
  }
  return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL MockSetLatencyMarkerNV(
    VkDevice, VkSwapchainKHR, const VkSetLatencyMarkerInfoNV* info) {
  if (info != nullptr) {
    g_mock->nv_markers.push_back({info->marker, info->presentID});
  }
}

VKAPI_ATTR VkResult VKAPI_CALL MockCreateSemaphore(
    VkDevice, const VkSemaphoreCreateInfo*, const VkAllocationCallbacks*,
    VkSemaphore* sem) {
  *sem = reinterpret_cast<VkSemaphore>(0x5001ULL);
  return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL MockDestroySemaphore(
    VkDevice, VkSemaphore, const VkAllocationCallbacks*) {}

VKAPI_ATTR VkResult VKAPI_CALL MockWaitSemaphores(
    VkDevice, const VkSemaphoreWaitInfo* info, std::uint64_t) {
  if (info != nullptr && info->semaphoreCount > 0 && info->pValues != nullptr) {
    g_mock->nv_wait_values.push_back(info->pValues[0]);
  }
  return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL MockSetTimingQueueSize(
    VkDevice, VkSwapchainKHR, std::uint32_t size) {
  g_mock->timing_queue_size = size;
  return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL MockGetTimingProperties(
    VkDevice, VkSwapchainKHR, VkSwapchainTimingPropertiesEXT* props,
    std::uint64_t* counter) {
  props->refreshDuration = 16666666ULL;
  props->refreshInterval = 16666666ULL;
  *counter = 1;
  return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL MockGetTimeDomainProperties(
    VkDevice, VkSwapchainKHR, VkSwapchainTimeDomainPropertiesEXT* props,
    std::uint64_t* counter) {
  *counter = 1;
  if (props->timeDomainCount > 0) {
    props->pTimeDomains[0] = g_mock->timing_domain;
    props->pTimeDomainIds[0] = 42;
    props->timeDomainCount = 1;
  }
  return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL MockGetCalibratedTimestampsKHR(
    VkDevice, std::uint32_t count, const VkCalibratedTimestampInfoKHR* infos,
    std::uint64_t* timestamps, std::uint64_t* max_deviation) {
  *max_deviation = 1000;
  const std::uint64_t now = NowMonotonicNs();
  for (std::uint32_t i = 0; i < count; ++i) {
    if (infos[i].timeDomain == VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR) {
      timestamps[i] = now;
    } else {
      const auto* sc_ts =
          reinterpret_cast<const VkSwapchainCalibratedTimestampInfoEXT*>(
              FindStruct(
                  infos[i].pNext,
                  VK_STRUCTURE_TYPE_SWAPCHAIN_CALIBRATED_TIMESTAMP_INFO_EXT));
      std::int64_t offset = g_mock->scanout_domain_offset_ns;
      if (sc_ts != nullptr &&
          (sc_ts->presentStage &
           VK_PRESENT_STAGE_QUEUE_OPERATIONS_END_BIT_EXT) != 0) {
        offset = g_mock->queue_end_domain_offset_ns;
      }
      timestamps[i] =
          static_cast<std::uint64_t>(static_cast<std::int64_t>(now) + offset);
    }
  }
  return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL MockGetPastPresentationTiming(
    VkDevice, const VkPastPresentationTimingInfoEXT*,
    VkPastPresentationTimingPropertiesEXT* props) {
  const std::uint32_t n = std::min<std::uint32_t>(
      props->presentationTimingCount,
      static_cast<std::uint32_t>(g_mock->pending_reports.size()));
  for (std::uint32_t i = 0; i < n; ++i) {
    const auto& src = g_mock->pending_reports[i];
    auto& dst = props->pPresentationTimings[i];
    dst.presentId = src.present_id;
    dst.timeDomain = g_mock->timing_domain;
    dst.timeDomainId = 42;
    dst.reportComplete = VK_TRUE;
    dst.presentStageCount = 2;
    dst.pPresentStages[0] = {VK_PRESENT_STAGE_QUEUE_OPERATIONS_END_BIT_EXT,
                             src.queue_end_ns};
    dst.pPresentStages[1] = {VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT,
                             src.scanout_ns};
  }
  props->presentationTimingCount = n;
  g_mock->pending_reports.erase(g_mock->pending_reports.begin(),
                                g_mock->pending_reports.begin() + n);
  return g_mock->pending_reports.empty() ? VK_SUCCESS : VK_INCOMPLETE;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL MockGetDeviceProcAddr(
    VkDevice, const char* name) {
  if (std::strcmp(name, "vkWaitForPresentKHR") == 0)
    return reinterpret_cast<PFN_vkVoidFunction>(MockWaitForPresentKHR);
  if (std::strcmp(name, "vkWaitForPresent2KHR") == 0)
    return reinterpret_cast<PFN_vkVoidFunction>(MockWaitForPresent2KHR);
  if (std::strcmp(name, "vkAntiLagUpdateAMD") == 0)
    return reinterpret_cast<PFN_vkVoidFunction>(MockAntiLagUpdateAMD);
  if (std::strcmp(name, "vkSetLatencySleepModeNV") == 0)
    return reinterpret_cast<PFN_vkVoidFunction>(MockSetLatencySleepModeNV);
  if (std::strcmp(name, "vkLatencySleepNV") == 0)
    return reinterpret_cast<PFN_vkVoidFunction>(MockLatencySleepNV);
  if (std::strcmp(name, "vkSetLatencyMarkerNV") == 0)
    return reinterpret_cast<PFN_vkVoidFunction>(MockSetLatencyMarkerNV);
  if (std::strcmp(name, "vkCreateSemaphore") == 0)
    return reinterpret_cast<PFN_vkVoidFunction>(MockCreateSemaphore);
  if (std::strcmp(name, "vkDestroySemaphore") == 0)
    return reinterpret_cast<PFN_vkVoidFunction>(MockDestroySemaphore);
  if (std::strcmp(name, "vkWaitSemaphores") == 0)
    return reinterpret_cast<PFN_vkVoidFunction>(MockWaitSemaphores);
  if (std::strcmp(name, "vkSetSwapchainPresentTimingQueueSizeEXT") == 0)
    return reinterpret_cast<PFN_vkVoidFunction>(MockSetTimingQueueSize);
  if (std::strcmp(name, "vkGetSwapchainTimingPropertiesEXT") == 0)
    return reinterpret_cast<PFN_vkVoidFunction>(MockGetTimingProperties);
  if (std::strcmp(name, "vkGetSwapchainTimeDomainPropertiesEXT") == 0)
    return reinterpret_cast<PFN_vkVoidFunction>(MockGetTimeDomainProperties);
  if (std::strcmp(name, "vkGetPastPresentationTimingEXT") == 0)
    return reinterpret_cast<PFN_vkVoidFunction>(MockGetPastPresentationTiming);
  if (std::strcmp(name, "vkGetCalibratedTimestampsKHR") == 0)
    return reinterpret_cast<PFN_vkVoidFunction>(MockGetCalibratedTimestampsKHR);
  return nullptr;
}

VKAPI_ATTR VkResult VKAPI_CALL MockQueuePresent(
    VkQueue, const VkPresentInfoKHR* info) {
  if (const auto* id2 = reinterpret_cast<const VkPresentId2KHR*>(
          FindStruct(info->pNext, VK_STRUCTURE_TYPE_PRESENT_ID_2_KHR));
      id2 != nullptr && id2->swapchainCount > 0) {
    g_mock->presented_ids_v2.push_back(id2->pPresentIds[0]);
  }
  if (const auto* id1 = reinterpret_cast<const VkPresentIdKHR*>(
          FindStruct(info->pNext, VK_STRUCTURE_TYPE_PRESENT_ID_KHR));
      id1 != nullptr && id1->swapchainCount > 0) {
    g_mock->presented_ids_v1.push_back(id1->pPresentIds[0]);
  }
  if (FindStruct(info->pNext, VK_STRUCTURE_TYPE_PRESENT_TIMINGS_INFO_EXT) !=
      nullptr) {
    g_mock->saw_timing_request = true;
  }
  return VK_SUCCESS;
}

TEST(VulkanPresentPacingTest, ParsesConfigDefaultsAndOverrides) {
  const PresentPacingConfig defaults = ParsePresentPacingConfig(
      nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
  EXPECT_EQ(defaults.max_frames_in_flight, 0U);
  EXPECT_FALSE(defaults.vendor_low_latency_enabled);
  EXPECT_FALSE(defaults.timing_trace);
  EXPECT_EQ(defaults.wait_timeout_ms, 100U);

  const PresentPacingConfig disabled = ParsePresentPacingConfig(
      "0", "2", "off", nullptr, "1", nullptr, "5000");
  EXPECT_EQ(disabled.max_frames_in_flight, 0U);
  EXPECT_FALSE(disabled.vendor_low_latency_enabled);
  EXPECT_TRUE(disabled.timing_trace);
  EXPECT_EQ(disabled.wait_timeout_ms, 1000U);

  const PresentPacingConfig opt_in_pacing = ParsePresentPacingConfig(
      "1", nullptr, "1", nullptr, nullptr, "1", "0");
  EXPECT_EQ(opt_in_pacing.max_frames_in_flight, 1U);
  EXPECT_TRUE(opt_in_pacing.vendor_low_latency_enabled);
  EXPECT_TRUE(opt_in_pacing.timing_trace);
  EXPECT_EQ(opt_in_pacing.wait_timeout_ms, 1U);

  const PresentPacingConfig alias_and_mif = ParsePresentPacingConfig(
      nullptr, "3", nullptr, "1", "0", "1", "42");
  EXPECT_EQ(alias_and_mif.max_frames_in_flight, 3U);
  EXPECT_TRUE(alias_and_mif.vendor_low_latency_enabled);
  EXPECT_FALSE(alias_and_mif.timing_trace);
  EXPECT_EQ(alias_and_mif.wait_timeout_ms, 42U);
}

TEST(VulkanPresentPacingTest, NegotiatesV2AmdAndTimingWithoutDuplicates) {
  MockVulkanEnv mock;
  g_mock = &mock;
  mock.supported_extensions = {
      VK_KHR_SWAPCHAIN_EXTENSION_NAME,
      VK_KHR_PRESENT_ID_EXTENSION_NAME,
      VK_KHR_PRESENT_WAIT_EXTENSION_NAME,
      VK_KHR_PRESENT_ID_2_EXTENSION_NAME,
      VK_KHR_PRESENT_WAIT_2_EXTENSION_NAME,
      VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME,
      VK_EXT_PRESENT_TIMING_EXTENSION_NAME,
      VK_AMD_ANTI_LAG_EXTENSION_NAME,
      VK_KHR_PRESENT_MODE_FIFO_LATEST_READY_EXTENSION_NAME,
  };
  mock.present_id1_feat = true;
  mock.present_wait1_feat = true;
  mock.present_id2_feat = true;
  mock.present_wait2_feat = true;
  mock.present_timing_feat = true;
  mock.anti_lag_feat = true;
  mock.fifo_latest_ready_feat = true;

  PresentPacingConfig cfg = ParsePresentPacingConfig(
      "1", "1", "1", nullptr, "1", nullptr, "100");
  VulkanPresentPacing pacing(cfg);

  const char* caller_exts[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME,
                               VK_KHR_PRESENT_ID_2_EXTENSION_NAME};
  VkPhysicalDevicePresentId2FeaturesKHR caller_id2{};
  caller_id2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_2_FEATURES_KHR;
  caller_id2.presentId2 = VK_TRUE;

  VkDeviceCreateInfo info{};
  info.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
  info.pNext = &caller_id2;
  info.enabledExtensionCount = 2;
  info.ppEnabledExtensionNames = caller_exts;

  DevicePacingNegotiation neg;
  pacing.PrepareDeviceCreateInfo(
      reinterpret_cast<VkPhysicalDevice>(1), info, true, true,
      MockEnumerateDeviceExtensions, MockGetPhysicalDeviceFeatures2, &neg);

  EXPECT_TRUE(neg.present_id2);
  EXPECT_TRUE(neg.present_wait2);
  EXPECT_FALSE(neg.present_id1);
  EXPECT_FALSE(neg.present_wait1);
  EXPECT_TRUE(neg.present_timing);
  EXPECT_TRUE(neg.anti_lag);
  EXPECT_FALSE(neg.nv_low_latency2);
  EXPECT_TRUE(neg.fifo_latest_ready);

  EXPECT_EQ(CountExtensions(neg.host_info, VK_KHR_PRESENT_ID_2_EXTENSION_NAME),
            1);
  EXPECT_TRUE(
      HasExtension(neg.host_info, VK_KHR_PRESENT_WAIT_2_EXTENSION_NAME));
  EXPECT_TRUE(
      HasExtension(neg.host_info, VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME));
  EXPECT_TRUE(HasExtension(neg.host_info, VK_EXT_PRESENT_TIMING_EXTENSION_NAME));
  EXPECT_TRUE(HasExtension(neg.host_info, VK_AMD_ANTI_LAG_EXTENSION_NAME));
  EXPECT_TRUE(HasExtension(
      neg.host_info, VK_KHR_PRESENT_MODE_FIFO_LATEST_READY_EXTENSION_NAME));
  EXPECT_EQ(
      CountStructs(neg.host_info.pNext,
                   VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_2_FEATURES_KHR),
      1);
}

TEST(VulkanPresentPacingTest, FallsBackToV1AndLeavesComputeDevicesUntouched) {
  MockVulkanEnv mock;
  g_mock = &mock;
  mock.supported_extensions = {
      VK_KHR_SWAPCHAIN_EXTENSION_NAME,
      VK_KHR_PRESENT_ID_EXTENSION_NAME,
      VK_KHR_PRESENT_WAIT_EXTENSION_NAME,
  };
  mock.present_id1_feat = true;
  mock.present_wait1_feat = true;

  PresentPacingConfig cfg = ParsePresentPacingConfig(
      "1", "1", "1", nullptr, "0", nullptr, "100");
  VulkanPresentPacing pacing(cfg);

  const char* swap_exts[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
  VkDeviceCreateInfo swap_info{};
  swap_info.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
  swap_info.enabledExtensionCount = 1;
  swap_info.ppEnabledExtensionNames = swap_exts;

  DevicePacingNegotiation swap_neg;
  pacing.PrepareDeviceCreateInfo(
      reinterpret_cast<VkPhysicalDevice>(1), swap_info, true, true,
      MockEnumerateDeviceExtensions, MockGetPhysicalDeviceFeatures2, &swap_neg);
  EXPECT_TRUE(swap_neg.present_id1);
  EXPECT_TRUE(swap_neg.present_wait1);
  EXPECT_FALSE(swap_neg.present_id2);
  EXPECT_TRUE(
      HasExtension(swap_neg.host_info, VK_KHR_PRESENT_WAIT_EXTENSION_NAME));

  // Compute-only device without VK_KHR_swapchain stays untouched.
  VkDeviceCreateInfo compute_info{};
  compute_info.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
  DevicePacingNegotiation compute_neg;
  pacing.PrepareDeviceCreateInfo(
      reinterpret_cast<VkPhysicalDevice>(1), compute_info, true, true,
      MockEnumerateDeviceExtensions, MockGetPhysicalDeviceFeatures2,
      &compute_neg);
  EXPECT_EQ(compute_neg.host_info.enabledExtensionCount, 0U);
  EXPECT_EQ(compute_neg.host_info.pNext, nullptr);
  EXPECT_FALSE(compute_neg.present_id1);
  EXPECT_FALSE(compute_neg.present_wait1);
}

TEST(VulkanPresentPacingTest, PacingMathTimeoutsAndAmdAntiLagHooks) {
  MockVulkanEnv mock;
  g_mock = &mock;
  mock.supported_extensions = {
      VK_KHR_SWAPCHAIN_EXTENSION_NAME,
      VK_KHR_PRESENT_ID_2_EXTENSION_NAME,
      VK_KHR_PRESENT_WAIT_2_EXTENSION_NAME,
      VK_AMD_ANTI_LAG_EXTENSION_NAME,
  };
  mock.present_id2_feat = true;
  mock.present_wait2_feat = true;
  mock.anti_lag_feat = true;

  PresentPacingConfig cfg = ParsePresentPacingConfig(
      "1", "2", "1", nullptr, "0", nullptr, "50");
  VulkanPresentPacing pacing(cfg);

  const VkDevice dev = reinterpret_cast<VkDevice>(0x100);
  const VkPhysicalDevice phys = reinterpret_cast<VkPhysicalDevice>(0x10);
  const VkSwapchainKHR sc = reinterpret_cast<VkSwapchainKHR>(0x200);
  const VkQueue queue = reinterpret_cast<VkQueue>(0x300);

  const char* exts[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
  VkDeviceCreateInfo dev_info{};
  dev_info.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
  dev_info.enabledExtensionCount = 1;
  dev_info.ppEnabledExtensionNames = exts;

  DevicePacingNegotiation neg;
  pacing.PrepareDeviceCreateInfo(phys, dev_info, true, true,
                                 MockEnumerateDeviceExtensions,
                                 MockGetPhysicalDeviceFeatures2, &neg);
  pacing.RegisterDevice(dev, phys, neg, MockGetDeviceProcAddr,
                        MockGetSurfaceCapabilities2KHR);

  VkSwapchainCreateInfoKHR sc_info{};
  sc_info.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
  sc_info.surface = reinterpret_cast<VkSurfaceKHR>(0x50);
  SwapchainPacingSetup setup;
  pacing.PrepareSwapchainCreateInfo(dev, &sc_info, &setup);
  EXPECT_TRUE((sc_info.flags & VK_SWAPCHAIN_CREATE_PRESENT_ID_2_BIT_KHR) != 0);
  EXPECT_TRUE((sc_info.flags & VK_SWAPCHAIN_CREATE_PRESENT_WAIT_2_BIT_KHR) !=
              0);
  pacing.RegisterSwapchain(dev, sc, setup);

  std::uint32_t img = 0;
  VkPresentInfoKHR pres{};
  pres.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
  pres.swapchainCount = 1;
  pres.pSwapchains = &sc;
  pres.pImageIndices = &img;

  // Frame 1 & Frame 2: max_frames_in_flight=2 should not wait yet on acquire 1
  // or 2 (wait starts once last_presented_id >= 2, waiting for target_id=1).
  pacing.BeforeAcquireNextImage(dev, sc);
  EXPECT_TRUE(mock.wait2_ids.empty());
  EXPECT_EQ(pacing.QueuePresent(queue, dev, &pres, MockQueuePresent),
            VK_SUCCESS);

  pacing.BeforeAcquireNextImage(dev, sc);
  EXPECT_TRUE(mock.wait2_ids.empty());
  EXPECT_EQ(pacing.QueuePresent(queue, dev, &pres, MockQueuePresent),
            VK_SUCCESS);

  // Frame 3: last_presented_id == 2 -> wait on target_id = 2 - (2 - 1) = 1.
  mock.wait2_result = VK_TIMEOUT;
  pacing.BeforeAcquireNextImage(dev, sc);
  ASSERT_EQ(mock.wait2_ids.size(), 1U);
  EXPECT_EQ(mock.wait2_ids[0], 1U);
  EXPECT_EQ(mock.wait2_timeouts[0], 50000000ULL);

  VulkanPresentPacing::SwapchainDiagnostics diag;
  ASSERT_TRUE(pacing.GetSwapchainDiagnostics(dev, sc, &diag));
  EXPECT_EQ(diag.wait_timeouts, 1U);
  EXPECT_EQ(diag.last_waited_id, 0U);

  // Retry succeeds on Frame 3 present -> next acquire waits for target_id = 2.
  mock.wait2_result = VK_SUCCESS;
  EXPECT_EQ(pacing.QueuePresent(queue, dev, &pres, MockQueuePresent),
            VK_SUCCESS);
  pacing.BeforeAcquireNextImage(dev, sc);
  ASSERT_EQ(mock.wait2_ids.size(), 2U);
  EXPECT_EQ(mock.wait2_ids[1], 2U);

  // Verify Anti-Lag received alternating INPUT and PRESENT markers with
  // matching frame indices.
  ASSERT_GE(mock.anti_lag_calls.size(), 6U);
  EXPECT_EQ(mock.anti_lag_calls[0].stage, VK_ANTI_LAG_STAGE_INPUT_AMD);
  EXPECT_EQ(mock.anti_lag_calls[0].frame_index, 1U);
  EXPECT_EQ(mock.anti_lag_calls[1].stage, VK_ANTI_LAG_STAGE_PRESENT_AMD);
  EXPECT_EQ(mock.anti_lag_calls[1].frame_index, 1U);

  pacing.DestroySwapchain(dev, sc);
  pacing.DestroyDevice(dev);
}

TEST(VulkanPresentPacingTest, NegotiatesAndDrivesNvidiaLowLatency2) {
  MockVulkanEnv mock;
  g_mock = &mock;
  mock.supported_extensions = {
      VK_KHR_SWAPCHAIN_EXTENSION_NAME,
      VK_KHR_PRESENT_ID_2_EXTENSION_NAME,
      VK_KHR_PRESENT_WAIT_2_EXTENSION_NAME,
      VK_NV_LOW_LATENCY_2_EXTENSION_NAME,
  };
  mock.present_id2_feat = true;
  mock.present_wait2_feat = true;

  PresentPacingConfig cfg = ParsePresentPacingConfig(
      "1", "1", "1", nullptr, "0", nullptr, "100");
  VulkanPresentPacing pacing(cfg);

  const VkDevice dev = reinterpret_cast<VkDevice>(0x101);
  const VkPhysicalDevice phys = reinterpret_cast<VkPhysicalDevice>(0x11);
  const VkSwapchainKHR sc = reinterpret_cast<VkSwapchainKHR>(0x201);
  const VkQueue queue = reinterpret_cast<VkQueue>(0x301);

  const char* exts[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
  VkDeviceCreateInfo dev_info{};
  dev_info.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
  dev_info.enabledExtensionCount = 1;
  dev_info.ppEnabledExtensionNames = exts;

  // Requires timeline semaphore; without it NV_low_latency2 is skipped.
  DevicePacingNegotiation neg_no_tl;
  pacing.PrepareDeviceCreateInfo(phys, dev_info, true, false,
                                 MockEnumerateDeviceExtensions,
                                 MockGetPhysicalDeviceFeatures2, &neg_no_tl);
  EXPECT_FALSE(neg_no_tl.nv_low_latency2);

  DevicePacingNegotiation neg;
  pacing.PrepareDeviceCreateInfo(phys, dev_info, true, true,
                                 MockEnumerateDeviceExtensions,
                                 MockGetPhysicalDeviceFeatures2, &neg);
  EXPECT_TRUE(neg.nv_low_latency2);
  EXPECT_TRUE(HasExtension(neg.host_info, VK_NV_LOW_LATENCY_2_EXTENSION_NAME));

  pacing.RegisterDevice(dev, phys, neg, MockGetDeviceProcAddr,
                        MockGetSurfaceCapabilities2KHR);

  VkSwapchainCreateInfoKHR sc_info{};
  sc_info.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
  sc_info.surface = reinterpret_cast<VkSurfaceKHR>(0x51);
  SwapchainPacingSetup setup;
  pacing.PrepareSwapchainCreateInfo(dev, &sc_info, &setup);
  EXPECT_TRUE(setup.use_nv_low_latency2);
  EXPECT_NE(FindStruct(sc_info.pNext,
                       VK_STRUCTURE_TYPE_SWAPCHAIN_LATENCY_CREATE_INFO_NV),
            nullptr);
  pacing.RegisterSwapchain(dev, sc, setup);
  EXPECT_TRUE(mock.nv_sleep_mode_called);

  std::uint32_t img = 0;
  VkPresentInfoKHR pres{};
  pres.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
  pres.swapchainCount = 1;
  pres.pSwapchains = &sc;
  pres.pImageIndices = &img;

  pacing.BeforeAcquireNextImage(dev, sc);
  EXPECT_EQ(pacing.QueuePresent(queue, dev, &pres, MockQueuePresent),
            VK_SUCCESS);

  ASSERT_EQ(mock.nv_sleep_values.size(), 1U);
  ASSERT_EQ(mock.nv_wait_values.size(), 1U);
  EXPECT_EQ(mock.nv_sleep_values[0], 1U);
  EXPECT_EQ(mock.nv_wait_values[0], 1U);

  ASSERT_EQ(mock.nv_markers.size(), 3U);
  EXPECT_EQ(mock.nv_markers[0].marker, VK_LATENCY_MARKER_SIMULATION_START_NV);
  EXPECT_EQ(mock.nv_markers[0].present_id, 1U);
  EXPECT_EQ(mock.nv_markers[1].marker, VK_LATENCY_MARKER_PRESENT_START_NV);
  EXPECT_EQ(mock.nv_markers[1].present_id, 1U);
  EXPECT_EQ(mock.nv_markers[2].marker, VK_LATENCY_MARKER_PRESENT_END_NV);
  EXPECT_EQ(mock.nv_markers[2].present_id, 1U);

  pacing.DestroySwapchain(dev, sc);
  pacing.DestroyDevice(dev);
}

TEST(VulkanPresentPacingTest, CorrelatesPresentTimingPercentiles) {
  MockVulkanEnv mock;
  g_mock = &mock;
  mock.supported_extensions = {
      VK_KHR_SWAPCHAIN_EXTENSION_NAME,
      VK_KHR_PRESENT_ID_2_EXTENSION_NAME,
      VK_KHR_PRESENT_WAIT_2_EXTENSION_NAME,
      VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME,
      VK_EXT_PRESENT_TIMING_EXTENSION_NAME,
  };
  mock.present_id2_feat = true;
  mock.present_wait2_feat = true;
  mock.present_timing_feat = true;

  PresentPacingConfig cfg = ParsePresentPacingConfig(
      "0", nullptr, "0", nullptr, "1", nullptr, "100");
  VulkanPresentPacing pacing(cfg);

  const VkDevice dev = reinterpret_cast<VkDevice>(0x102);
  const VkPhysicalDevice phys = reinterpret_cast<VkPhysicalDevice>(0x12);
  const VkSwapchainKHR sc = reinterpret_cast<VkSwapchainKHR>(0x202);
  const VkQueue queue = reinterpret_cast<VkQueue>(0x302);

  const char* exts[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
  VkDeviceCreateInfo dev_info{};
  dev_info.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
  dev_info.enabledExtensionCount = 1;
  dev_info.ppEnabledExtensionNames = exts;

  DevicePacingNegotiation neg;
  pacing.PrepareDeviceCreateInfo(phys, dev_info, true, true,
                                 MockEnumerateDeviceExtensions,
                                 MockGetPhysicalDeviceFeatures2, &neg);
  EXPECT_TRUE(neg.present_timing);
  EXPECT_FALSE(neg.present_wait2);  // Pacing disabled by MOCKTAIL_PRESENT_PACING=0
  pacing.RegisterDevice(dev, phys, neg, MockGetDeviceProcAddr,
                        MockGetSurfaceCapabilities2KHR);

  VkSwapchainCreateInfoKHR sc_info{};
  sc_info.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
  sc_info.surface = reinterpret_cast<VkSurfaceKHR>(0x52);
  SwapchainPacingSetup setup;
  pacing.PrepareSwapchainCreateInfo(dev, &sc_info, &setup);
  EXPECT_TRUE(setup.use_present_timing);
  EXPECT_TRUE((sc_info.flags & VK_SWAPCHAIN_CREATE_PRESENT_TIMING_BIT_EXT) !=
              0);
  EXPECT_FALSE((sc_info.flags & VK_SWAPCHAIN_CREATE_PRESENT_WAIT_2_BIT_KHR) !=
               0);
  pacing.RegisterSwapchain(dev, sc, setup);
  EXPECT_EQ(mock.timing_queue_size, 64U);

  std::uint32_t img = 0;
  VkPresentInfoKHR pres{};
  pres.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
  pres.swapchainCount = 1;
  pres.pSwapchains = &sc;
  pres.pImageIndices = &img;

  for (std::uint64_t id = 1; id <= 5; ++id) {
    pacing.BeforeAcquireNextImage(dev, sc);
    const std::uint64_t t = NowMonotonicNs();
    mock.pending_reports.push_back({id, t + 4000000ULL, t + 12000000ULL});
    EXPECT_EQ(pacing.QueuePresent(queue, dev, &pres, MockQueuePresent),
              VK_SUCCESS);
  }
  EXPECT_TRUE(mock.saw_timing_request);

  VulkanPresentPacing::SwapchainDiagnostics diag;
  ASSERT_TRUE(pacing.GetSwapchainDiagnostics(dev, sc, &diag));
  EXPECT_EQ(diag.timing_samples, 5U);
  EXPECT_GE(diag.submit_to_scanout_p50_ms, 10.0);
  EXPECT_LE(diag.submit_to_scanout_p50_ms, 15.0);
  EXPECT_GE(diag.queue_end_p50_ms, 3.0);
  EXPECT_LE(diag.queue_end_p50_ms, 6.0);

  pacing.DestroySwapchain(dev, sc);
  pacing.DestroyDevice(dev);
}

TEST(VulkanPresentPacingTest, CalibratesPresentStageLocalDomainToMonotonic) {
  MockVulkanEnv mock;
  g_mock = &mock;
  mock.supported_extensions = {
      VK_KHR_SWAPCHAIN_EXTENSION_NAME,
      VK_KHR_PRESENT_ID_2_EXTENSION_NAME,
      VK_KHR_PRESENT_WAIT_2_EXTENSION_NAME,
      VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME,
      VK_EXT_PRESENT_TIMING_EXTENSION_NAME,
  };
  mock.present_id2_feat = true;
  mock.present_wait2_feat = true;
  mock.present_timing_feat = true;
  mock.timing_domain = VK_TIME_DOMAIN_PRESENT_STAGE_LOCAL_EXT;
  mock.scanout_domain_offset_ns = 1000000000000LL;   // +1000s local clock
  mock.queue_end_domain_offset_ns = 500000000000LL;  // +500s local clock

  PresentPacingConfig cfg = ParsePresentPacingConfig(
      "0", nullptr, "0", nullptr, "1", nullptr, "100");
  VulkanPresentPacing pacing(cfg);

  const VkDevice dev = reinterpret_cast<VkDevice>(0x103);
  const VkPhysicalDevice phys = reinterpret_cast<VkPhysicalDevice>(0x13);
  const VkSwapchainKHR sc = reinterpret_cast<VkSwapchainKHR>(0x203);
  const VkQueue queue = reinterpret_cast<VkQueue>(0x303);

  const char* exts[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
  VkDeviceCreateInfo dev_info{};
  dev_info.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
  dev_info.enabledExtensionCount = 1;
  dev_info.ppEnabledExtensionNames = exts;

  DevicePacingNegotiation neg;
  pacing.PrepareDeviceCreateInfo(phys, dev_info, true, true,
                                 MockEnumerateDeviceExtensions,
                                 MockGetPhysicalDeviceFeatures2, &neg);
  pacing.RegisterDevice(dev, phys, neg, MockGetDeviceProcAddr,
                        MockGetSurfaceCapabilities2KHR);

  VkSwapchainCreateInfoKHR sc_info{};
  sc_info.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
  sc_info.surface = reinterpret_cast<VkSurfaceKHR>(0x53);
  SwapchainPacingSetup setup;
  pacing.PrepareSwapchainCreateInfo(dev, &sc_info, &setup);
  pacing.RegisterSwapchain(dev, sc, setup);

  std::uint32_t img = 0;
  VkPresentInfoKHR pres{};
  pres.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
  pres.swapchainCount = 1;
  pres.pSwapchains = &sc;
  pres.pImageIndices = &img;

  for (std::uint64_t id = 1; id <= 5; ++id) {
    pacing.BeforeAcquireNextImage(dev, sc);
    const std::uint64_t t = NowMonotonicNs();
    mock.pending_reports.push_back(
        {id,
         static_cast<std::uint64_t>(static_cast<std::int64_t>(t) +
                                    mock.queue_end_domain_offset_ns +
                                    4000000LL),
         static_cast<std::uint64_t>(static_cast<std::int64_t>(t) +
                                    mock.scanout_domain_offset_ns +
                                    14000000LL)});
    EXPECT_EQ(pacing.QueuePresent(queue, dev, &pres, MockQueuePresent),
              VK_SUCCESS);
  }

  VulkanPresentPacing::SwapchainDiagnostics diag;
  ASSERT_TRUE(pacing.GetSwapchainDiagnostics(dev, sc, &diag));
  EXPECT_EQ(diag.timing_samples, 5U);
  EXPECT_GE(diag.submit_to_scanout_p50_ms, 12.0);
  EXPECT_LE(diag.submit_to_scanout_p50_ms, 17.0);
  EXPECT_GE(diag.queue_end_p50_ms, 2.5);
  EXPECT_LE(diag.queue_end_p50_ms, 6.0);

  pacing.DestroySwapchain(dev, sc);
  pacing.DestroyDevice(dev);
}

}  // namespace
