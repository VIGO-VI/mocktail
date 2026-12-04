#include "mocktail/graphics/vulkan_present_pacing.h"

#include <time.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <vector>

namespace mocktail::graphics {
namespace {

bool EqualsIgnoreCase(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) {
    return false;
  }
  for (std::size_t i = 0; i < a.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(a[i])) !=
        std::tolower(static_cast<unsigned char>(b[i]))) {
      return false;
    }
  }
  return true;
}

bool IsNonEmpty(const char* value) {
  return value != nullptr && value[0] != '\0';
}

bool IsExplicitFalse(const char* value) {
  if (!IsNonEmpty(value)) {
    return false;
  }
  const std::string_view sv(value);
  return sv == "0" || EqualsIgnoreCase(sv, "off") ||
         EqualsIgnoreCase(sv, "false") || EqualsIgnoreCase(sv, "no");
}

bool IsExplicitTrue(const char* value) {
  if (!IsNonEmpty(value)) {
    return false;
  }
  return !IsExplicitFalse(value);
}

bool ParseUint32(const char* value, std::uint32_t* out) {
  if (!IsNonEmpty(value) || out == nullptr) {
    return false;
  }
  const std::string_view sv(value);
  std::uint32_t parsed = 0;
  const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), parsed);
  if (ec != std::errc{} || ptr != sv.data() + sv.size()) {
    return false;
  }
  *out = parsed;
  return true;
}

std::uint64_t ClockNanos(bool monotonic_raw) {
  timespec ts{};
  const clockid_t clk =
#ifdef CLOCK_MONOTONIC_RAW
      monotonic_raw ? CLOCK_MONOTONIC_RAW : CLOCK_MONOTONIC;
#else
      CLOCK_MONOTONIC;
#endif
  if (clock_gettime(clk, &ts) != 0) {
    return 0;
  }
  return static_cast<std::uint64_t>(ts.tv_sec) * 1000000000ULL +
         static_cast<std::uint64_t>(ts.tv_nsec);
}

bool HasExtensionInList(const std::vector<std::string>& extensions,
                        const char* name) {
  if (name == nullptr) {
    return false;
  }
  return std::any_of(extensions.begin(), extensions.end(),
                     [name](const std::string& candidate) {
                       return candidate == name;
                     });
}

bool HasExtensionProperty(const std::vector<VkExtensionProperties>& props,
                          const char* name) {
  if (name == nullptr) {
    return false;
  }
  return std::any_of(props.begin(), props.end(),
                     [name](const VkExtensionProperties& prop) {
                       return std::strcmp(prop.extensionName, name) == 0;
                     });
}

void AppendExtensionUnique(std::vector<std::string>* extensions,
                           const char* name) {
  if (extensions == nullptr || name == nullptr) {
    return;
  }
  if (!HasExtensionInList(*extensions, name)) {
    extensions->emplace_back(name);
  }
}

bool HasStructInChain(const void* chain, VkStructureType sType) {
  const auto* current = static_cast<const VkBaseInStructure*>(chain);
  while (current != nullptr) {
    if (current->sType == sType) {
      return true;
    }
    current = current->pNext;
  }
  return false;
}

template <typename FeatureStruct>
void PrependFeatureToChain(void** head, FeatureStruct* node,
                           VkStructureType sType) {
  if (HasStructInChain(*head, sType)) {
    return;
  }
  node->pNext = *head;
  *head = node;
}

double PercentileMs(std::vector<std::uint64_t> values, double percentile) {
  if (values.empty()) {
    return 0.0;
  }
  std::sort(values.begin(), values.end());
  const std::size_t idx = static_cast<std::size_t>(
      percentile * static_cast<double>(values.size() - 1));
  return static_cast<double>(values[idx]) / 1000000.0;
}

double MaxMs(const std::vector<std::uint64_t>& values) {
  if (values.empty()) {
    return 0.0;
  }
  const auto it = std::max_element(values.begin(), values.end());
  return static_cast<double>(*it) / 1000000.0;
}

#ifdef VK_EXT_present_timing
const char* TimeDomainName(VkTimeDomainKHR domain) {
  switch (domain) {
    case VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR:
      return "CLOCK_MONOTONIC";
    case VK_TIME_DOMAIN_CLOCK_MONOTONIC_RAW_KHR:
      return "CLOCK_MONOTONIC_RAW";
    case VK_TIME_DOMAIN_DEVICE_KHR:
      return "DEVICE";
    case VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR:
      return "QPC";
    case VK_TIME_DOMAIN_PRESENT_STAGE_LOCAL_EXT:
      return "PRESENT_STAGE_LOCAL";
    case VK_TIME_DOMAIN_SWAPCHAIN_LOCAL_EXT:
      return "SWAPCHAIN_LOCAL";
    default:
      return "OTHER";
  }
}

bool CalibrateStageToMonotonic(
    PFN_vkGetCalibratedTimestampsKHR get_calibrated_timestamps,
    VkDevice device, VkSwapchainKHR swapchain, VkTimeDomainKHR domain,
    std::uint64_t domain_id, VkPresentStageFlagsEXT stage_bit,
    std::int64_t* offset_ns) {
  if (get_calibrated_timestamps == nullptr || offset_ns == nullptr) {
    return false;
  }
  VkSwapchainCalibratedTimestampInfoEXT sc_ts{};
  sc_ts.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CALIBRATED_TIMESTAMP_INFO_EXT;
  sc_ts.swapchain = swapchain;
  sc_ts.presentStage = stage_bit;
  sc_ts.timeDomainId = domain_id;

  VkCalibratedTimestampInfoKHR infos[2]{};
  infos[0].sType = VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR;
  infos[0].timeDomain = VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR;
  infos[1].sType = VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR;
  infos[1].pNext = &sc_ts;
  infos[1].timeDomain = domain;

  std::uint64_t ts[2]{};
  std::uint64_t max_dev = 0;
  if (get_calibrated_timestamps(device, 2, infos, ts, &max_dev) != VK_SUCCESS) {
    return false;
  }
  *offset_ns =
      static_cast<std::int64_t>(ts[0]) - static_cast<std::int64_t>(ts[1]);
  return true;
}
#endif

constexpr std::size_t kMaxPresentSwapchainsOnStack = 8;

}  // namespace

PresentPacingConfig ParsePresentPacingConfig(
    const char* present_pacing_env, const char* max_frames_in_flight_env,
    const char* vendor_low_latency_env, const char* anti_lag_env,
    const char* present_timing_trace_env, const char* trace_fps_env,
    const char* wait_timeout_ms_env) {
  PresentPacingConfig config{};

  if (IsExplicitFalse(present_pacing_env)) {
    config.max_frames_in_flight = 0;
  } else {
    std::uint32_t parsed_in_flight = 0;
    if (ParseUint32(max_frames_in_flight_env, &parsed_in_flight)) {
      config.max_frames_in_flight = std::min<std::uint32_t>(parsed_in_flight, 4);
    } else if (IsExplicitTrue(present_pacing_env)) {
      config.max_frames_in_flight = 1;
    } else {
      config.max_frames_in_flight = 0;
    }
  }

  const char* vendor_setting = IsNonEmpty(vendor_low_latency_env)
                                   ? vendor_low_latency_env
                                   : anti_lag_env;
  config.vendor_low_latency_enabled = IsExplicitTrue(vendor_setting);

  if (IsNonEmpty(present_timing_trace_env)) {
    config.timing_trace = IsExplicitTrue(present_timing_trace_env);
  } else {
    config.timing_trace = IsExplicitTrue(trace_fps_env);
  }

  std::uint32_t timeout_ms = 100;
  if (ParseUint32(wait_timeout_ms_env, &timeout_ms)) {
    timeout_ms = std::clamp<std::uint32_t>(timeout_ms, 1, 1000);
  }
  config.wait_timeout_ms = timeout_ms;
  config.wait_timeout_ns = static_cast<std::uint64_t>(timeout_ms) * 1000000ULL;
  return config;
}

PresentPacingConfig CachedPresentPacingConfig() {
  static const PresentPacingConfig config = ParsePresentPacingConfig(
      std::getenv("MOCKTAIL_PRESENT_PACING"),
      std::getenv("MOCKTAIL_MAX_FRAMES_IN_FLIGHT"),
      std::getenv("MOCKTAIL_VENDOR_LOW_LATENCY"),
      std::getenv("MOCKTAIL_ANTI_LAG"),
      std::getenv("MOCKTAIL_PRESENT_TIMING_TRACE"),
      std::getenv("MOCKTAIL_TRACE_FPS"),
      std::getenv("MOCKTAIL_PRESENT_WAIT_TIMEOUT_MS"));
  return config;
}

VulkanPresentPacing::VulkanPresentPacing()
    : config_(CachedPresentPacingConfig()) {}

VulkanPresentPacing::VulkanPresentPacing(PresentPacingConfig config)
    : config_(config) {
  config_.max_frames_in_flight =
      std::min<std::uint32_t>(config_.max_frames_in_flight, 4);
  config_.wait_timeout_ms =
      std::clamp<std::uint32_t>(config_.wait_timeout_ms, 1, 1000);
  config_.wait_timeout_ns =
      static_cast<std::uint64_t>(config_.wait_timeout_ms) * 1000000ULL;
}

void VulkanPresentPacing::PrepareDeviceCreateInfo(
    VkPhysicalDevice physical_device, const VkDeviceCreateInfo& create_info,
    bool has_surface_capabilities2, bool has_timeline_semaphore,
    PFN_vkEnumerateDeviceExtensionProperties enumerate_device_extensions,
    PFN_vkGetPhysicalDeviceFeatures2 get_physical_device_features2,
    DevicePacingNegotiation* out) const {
  if (out == nullptr) {
    return;
  }
  out->host_info = create_info;
  out->extensions.clear();
  out->extension_ptrs.clear();
  out->present_id1 = false;
  out->present_wait1 = false;
  out->present_id2 = false;
  out->present_wait2 = false;
  out->present_timing = false;
  out->anti_lag = false;
  out->nv_low_latency2 = false;
  out->fifo_latest_ready = false;

  out->extensions.reserve(create_info.enabledExtensionCount + 8);
  for (std::uint32_t i = 0; i < create_info.enabledExtensionCount; ++i) {
    if (create_info.ppEnabledExtensionNames[i] != nullptr) {
      AppendExtensionUnique(&out->extensions,
                            create_info.ppEnabledExtensionNames[i]);
    }
  }

  if (!HasExtensionInList(out->extensions, VK_KHR_SWAPCHAIN_EXTENSION_NAME) ||
      physical_device == VK_NULL_HANDLE ||
      enumerate_device_extensions == nullptr) {
    return;
  }

  std::uint32_t ext_count = 0;
  if (enumerate_device_extensions(physical_device, nullptr, &ext_count,
                                  nullptr) != VK_SUCCESS ||
      ext_count == 0) {
    return;
  }
  std::vector<VkExtensionProperties> supported(ext_count);
  const VkResult enum_res = enumerate_device_extensions(
      physical_device, nullptr, &ext_count, supported.data());
  if (enum_res != VK_SUCCESS && enum_res != VK_INCOMPLETE) {
    return;
  }
  supported.resize(std::min<std::size_t>(ext_count, supported.size()));

  const bool timeline_available =
      has_timeline_semaphore ||
      HasStructInChain(
          create_info.pNext,
          VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES);

  bool cand_id2 = false;
  bool cand_wait2 = false;
  bool cand_id1 = false;
  bool cand_wait1 = false;
  bool cand_timing = false;
  bool cand_anti_lag = false;
  bool cand_nv_low_latency2 = false;
  const char* cand_fifo_ext = nullptr;

#ifdef VK_KHR_present_id2
  cand_id2 = has_surface_capabilities2 &&
             HasExtensionProperty(supported, VK_KHR_PRESENT_ID_2_EXTENSION_NAME);
#endif
#ifdef VK_KHR_present_wait2
  cand_wait2 =
      cand_id2 &&
      HasExtensionProperty(supported, VK_KHR_PRESENT_WAIT_2_EXTENSION_NAME);
#endif
#ifdef VK_KHR_present_id
  cand_id1 =
      HasExtensionProperty(supported, VK_KHR_PRESENT_ID_EXTENSION_NAME);
#endif
#ifdef VK_KHR_present_wait
  cand_wait1 =
      cand_id1 &&
      HasExtensionProperty(supported, VK_KHR_PRESENT_WAIT_EXTENSION_NAME);
#endif
#ifdef VK_EXT_present_timing
  cand_timing =
      config_.timing_trace && cand_id2 &&
      HasExtensionProperty(supported,
                           VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME) &&
      HasExtensionProperty(supported, VK_EXT_PRESENT_TIMING_EXTENSION_NAME);
#endif
#ifdef VK_AMD_anti_lag
  cand_anti_lag =
      config_.vendor_low_latency_enabled &&
      HasExtensionProperty(supported, VK_AMD_ANTI_LAG_EXTENSION_NAME);
#endif
#ifdef VK_NV_low_latency2
  cand_nv_low_latency2 =
      config_.vendor_low_latency_enabled && timeline_available &&
      HasExtensionProperty(supported, VK_NV_LOW_LATENCY_2_EXTENSION_NAME);
#endif
#ifdef VK_KHR_present_mode_fifo_latest_ready
  if (HasExtensionProperty(
          supported, VK_KHR_PRESENT_MODE_FIFO_LATEST_READY_EXTENSION_NAME)) {
    cand_fifo_ext = VK_KHR_PRESENT_MODE_FIFO_LATEST_READY_EXTENSION_NAME;
  }
#endif
#ifdef VK_EXT_present_mode_fifo_latest_ready
  if (cand_fifo_ext == nullptr &&
      HasExtensionProperty(
          supported, VK_EXT_PRESENT_MODE_FIFO_LATEST_READY_EXTENSION_NAME)) {
    cand_fifo_ext = VK_EXT_PRESENT_MODE_FIFO_LATEST_READY_EXTENSION_NAME;
  }
#endif

  // Query only feature structs whose extensions exist on this device.
  VkPhysicalDeviceFeatures2 queried{};
  queried.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  void* query_chain = nullptr;

#ifdef VK_KHR_present_id
  VkPhysicalDevicePresentIdFeaturesKHR q_id1{};
  q_id1.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR;
  if (cand_id1) {
    q_id1.pNext = query_chain;
    query_chain = &q_id1;
  }
#endif
#ifdef VK_KHR_present_wait
  VkPhysicalDevicePresentWaitFeaturesKHR q_wait1{};
  q_wait1.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR;
  if (cand_wait1) {
    q_wait1.pNext = query_chain;
    query_chain = &q_wait1;
  }
#endif
#ifdef VK_KHR_present_id2
  VkPhysicalDevicePresentId2FeaturesKHR q_id2{};
  q_id2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_2_FEATURES_KHR;
  if (cand_id2) {
    q_id2.pNext = query_chain;
    query_chain = &q_id2;
  }
#endif
#ifdef VK_KHR_present_wait2
  VkPhysicalDevicePresentWait2FeaturesKHR q_wait2{};
  q_wait2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_2_FEATURES_KHR;
  if (cand_wait2) {
    q_wait2.pNext = query_chain;
    query_chain = &q_wait2;
  }
#endif
#ifdef VK_EXT_present_timing
  VkPhysicalDevicePresentTimingFeaturesEXT q_timing{};
  q_timing.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_TIMING_FEATURES_EXT;
  if (cand_timing) {
    q_timing.pNext = query_chain;
    query_chain = &q_timing;
  }
#endif
#ifdef VK_AMD_anti_lag
  VkPhysicalDeviceAntiLagFeaturesAMD q_anti_lag{};
  q_anti_lag.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ANTI_LAG_FEATURES_AMD;
  if (cand_anti_lag) {
    q_anti_lag.pNext = query_chain;
    query_chain = &q_anti_lag;
  }
#endif
#ifdef VK_KHR_present_mode_fifo_latest_ready
  VkPhysicalDevicePresentModeFifoLatestReadyFeaturesKHR q_fifo{};
  q_fifo.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_MODE_FIFO_LATEST_READY_FEATURES_KHR;
  if (cand_fifo_ext != nullptr) {
    q_fifo.pNext = query_chain;
    query_chain = &q_fifo;
  }
#endif

  if (get_physical_device_features2 != nullptr && query_chain != nullptr) {
    queried.pNext = query_chain;
    get_physical_device_features2(physical_device, &queried);
  }

  bool id2_ok = false;
  bool wait2_ok = false;
  bool id1_ok = false;
  bool wait1_ok = false;
  bool timing_ok = false;
  bool anti_lag_ok = false;
  bool fifo_ok = false;

#ifdef VK_KHR_present_id2
  id2_ok = cand_id2 && q_id2.presentId2 == VK_TRUE;
#endif
#ifdef VK_KHR_present_wait2
  wait2_ok = id2_ok && cand_wait2 && q_wait2.presentWait2 == VK_TRUE;
#endif
#ifdef VK_KHR_present_id
  id1_ok = cand_id1 && q_id1.presentId == VK_TRUE;
#endif
#ifdef VK_KHR_present_wait
  wait1_ok = id1_ok && cand_wait1 && q_wait1.presentWait == VK_TRUE;
#endif
#ifdef VK_EXT_present_timing
  timing_ok = id2_ok && cand_timing && q_timing.presentTiming == VK_TRUE;
#endif
#ifdef VK_AMD_anti_lag
  anti_lag_ok = cand_anti_lag && q_anti_lag.antiLag == VK_TRUE;
#endif
#ifdef VK_KHR_present_mode_fifo_latest_ready
  fifo_ok = cand_fifo_ext != nullptr &&
            q_fifo.presentModeFifoLatestReady == VK_TRUE;
#endif

  const bool want_pacing = config_.max_frames_in_flight > 0;
  const bool want_timing = timing_ok && config_.timing_trace;
  const bool want_nv =
      cand_nv_low_latency2 && (id2_ok || id1_ok);

  void* chain_head = const_cast<void*>(create_info.pNext);

  // Prefer v2 (present_id2 + present_wait2), especially because
  // VK_EXT_present_timing also depends on present_id2. Fall back to v1 when v2
  // is unavailable and timing telemetry does not require v2.
  if (want_timing || (want_pacing && wait2_ok) || (want_nv && id2_ok)) {
#ifdef VK_KHR_present_id2
    if (id2_ok) {
      out->present_id2 = true;
      AppendExtensionUnique(&out->extensions,
                            VK_KHR_PRESENT_ID_2_EXTENSION_NAME);
      out->present_id2_features.sType =
          VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_2_FEATURES_KHR;
      out->present_id2_features.presentId2 = VK_TRUE;
      PrependFeatureToChain(
          &chain_head, &out->present_id2_features,
          VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_2_FEATURES_KHR);
    }
#endif
#ifdef VK_KHR_present_wait2
    if (want_pacing && wait2_ok && out->present_id2) {
      out->present_wait2 = true;
      AppendExtensionUnique(&out->extensions,
                            VK_KHR_PRESENT_WAIT_2_EXTENSION_NAME);
      out->present_wait2_features.sType =
          VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_2_FEATURES_KHR;
      out->present_wait2_features.presentWait2 = VK_TRUE;
      PrependFeatureToChain(
          &chain_head, &out->present_wait2_features,
          VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_2_FEATURES_KHR);
    }
#endif
#ifdef VK_EXT_present_timing
    if (want_timing && out->present_id2) {
      out->present_timing = true;
      AppendExtensionUnique(&out->extensions,
                            VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME);
      AppendExtensionUnique(&out->extensions,
                            VK_EXT_PRESENT_TIMING_EXTENSION_NAME);
      out->present_timing_features.sType =
          VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_TIMING_FEATURES_EXT;
      out->present_timing_features.presentTiming = VK_TRUE;
      out->present_timing_features.presentAtAbsoluteTime = VK_FALSE;
      out->present_timing_features.presentAtRelativeTime = VK_FALSE;
      PrependFeatureToChain(
          &chain_head, &out->present_timing_features,
          VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_TIMING_FEATURES_EXT);
    }
#endif
  }

  // Fallback to v1 when v2 was not selected.
  if (!out->present_id2 && ((want_pacing && wait1_ok) || (want_nv && id1_ok))) {
#ifdef VK_KHR_present_id
    out->present_id1 = true;
    AppendExtensionUnique(&out->extensions, VK_KHR_PRESENT_ID_EXTENSION_NAME);
    out->present_id_features.sType =
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR;
    out->present_id_features.presentId = VK_TRUE;
    PrependFeatureToChain(
        &chain_head, &out->present_id_features,
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR);
#endif
#ifdef VK_KHR_present_wait
    if (want_pacing && wait1_ok) {
      out->present_wait1 = true;
      AppendExtensionUnique(&out->extensions,
                            VK_KHR_PRESENT_WAIT_EXTENSION_NAME);
      out->present_wait_features.sType =
          VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR;
      out->present_wait_features.presentWait = VK_TRUE;
      PrependFeatureToChain(
          &chain_head, &out->present_wait_features,
          VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR);
    }
#endif
  }

#ifdef VK_AMD_anti_lag
  if (anti_lag_ok) {
    out->anti_lag = true;
    AppendExtensionUnique(&out->extensions, VK_AMD_ANTI_LAG_EXTENSION_NAME);
    out->anti_lag_features.sType =
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ANTI_LAG_FEATURES_AMD;
    out->anti_lag_features.antiLag = VK_TRUE;
    PrependFeatureToChain(
        &chain_head, &out->anti_lag_features,
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ANTI_LAG_FEATURES_AMD);
  }
#endif

#ifdef VK_NV_low_latency2
  if (cand_nv_low_latency2 && (out->present_id2 || out->present_id1)) {
    out->nv_low_latency2 = true;
    AppendExtensionUnique(&out->extensions,
                          VK_NV_LOW_LATENCY_2_EXTENSION_NAME);
  }
#endif

#ifdef VK_KHR_present_mode_fifo_latest_ready
  if (fifo_ok && cand_fifo_ext != nullptr) {
    out->fifo_latest_ready = true;
    AppendExtensionUnique(&out->extensions, cand_fifo_ext);
    out->fifo_latest_ready_features.sType =
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_MODE_FIFO_LATEST_READY_FEATURES_KHR;
    out->fifo_latest_ready_features.presentModeFifoLatestReady = VK_TRUE;
    PrependFeatureToChain(
        &chain_head, &out->fifo_latest_ready_features,
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_MODE_FIFO_LATEST_READY_FEATURES_KHR);
  }
#endif

  out->extension_ptrs.reserve(out->extensions.size());
  for (const std::string& ext : out->extensions) {
    out->extension_ptrs.push_back(ext.c_str());
  }
  out->host_info.pNext = chain_head;
  out->host_info.enabledExtensionCount =
      static_cast<std::uint32_t>(out->extension_ptrs.size());
  out->host_info.ppEnabledExtensionNames = out->extension_ptrs.data();
}

void VulkanPresentPacing::RegisterDevice(
    VkDevice device, VkPhysicalDevice physical_device,
    const DevicePacingNegotiation& negotiation,
    PFN_vkGetDeviceProcAddr get_device_proc_addr,
    PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR get_surface_capabilities2) {
  if (device == VK_NULL_HANDLE || get_device_proc_addr == nullptr) {
    return;
  }

  DeviceState state{};
  state.device = device;
  state.physical_device = physical_device;
  state.present_id1 = negotiation.present_id1;
  state.present_wait1 = negotiation.present_wait1;
  state.present_id2 = negotiation.present_id2;
  state.present_wait2 = negotiation.present_wait2;
  state.present_timing = negotiation.present_timing;
  state.anti_lag = negotiation.anti_lag;
  state.nv_low_latency2 = negotiation.nv_low_latency2;
  state.fifo_latest_ready = negotiation.fifo_latest_ready;
  state.get_surface_capabilities2 = get_surface_capabilities2;

#ifdef VK_KHR_present_wait
  if (state.present_wait1) {
    state.wait_for_present = reinterpret_cast<PFN_vkWaitForPresentKHR>(
        get_device_proc_addr(device, "vkWaitForPresentKHR"));
    if (state.wait_for_present == nullptr) {
      state.present_wait1 = false;
    }
  }
#endif
#ifdef VK_KHR_present_wait2
  if (state.present_wait2) {
    state.wait_for_present2 = reinterpret_cast<PFN_vkWaitForPresent2KHR>(
        get_device_proc_addr(device, "vkWaitForPresent2KHR"));
    if (state.wait_for_present2 == nullptr) {
      state.present_wait2 = false;
    }
  }
#endif
#ifdef VK_AMD_anti_lag
  if (state.anti_lag) {
    state.anti_lag_update = reinterpret_cast<PFN_vkAntiLagUpdateAMD>(
        get_device_proc_addr(device, "vkAntiLagUpdateAMD"));
    if (state.anti_lag_update == nullptr) {
      state.anti_lag = false;
    }
  }
#endif
#ifdef VK_NV_low_latency2
  if (state.nv_low_latency2) {
    state.set_latency_sleep_mode_nv =
        reinterpret_cast<PFN_vkSetLatencySleepModeNV>(
            get_device_proc_addr(device, "vkSetLatencySleepModeNV"));
    state.latency_sleep_nv = reinterpret_cast<PFN_vkLatencySleepNV>(
        get_device_proc_addr(device, "vkLatencySleepNV"));
    state.set_latency_marker_nv = reinterpret_cast<PFN_vkSetLatencyMarkerNV>(
        get_device_proc_addr(device, "vkSetLatencyMarkerNV"));
    state.create_semaphore = reinterpret_cast<PFN_vkCreateSemaphore>(
        get_device_proc_addr(device, "vkCreateSemaphore"));
    state.destroy_semaphore = reinterpret_cast<PFN_vkDestroySemaphore>(
        get_device_proc_addr(device, "vkDestroySemaphore"));
    state.wait_semaphores = reinterpret_cast<PFN_vkWaitSemaphores>(
        get_device_proc_addr(device, "vkWaitSemaphores"));
    if (state.wait_semaphores == nullptr) {
      state.wait_semaphores = reinterpret_cast<PFN_vkWaitSemaphores>(
          get_device_proc_addr(device, "vkWaitSemaphoresKHR"));
    }
    if (state.set_latency_sleep_mode_nv == nullptr ||
        state.latency_sleep_nv == nullptr ||
        state.set_latency_marker_nv == nullptr ||
        state.create_semaphore == nullptr ||
        state.destroy_semaphore == nullptr ||
        state.wait_semaphores == nullptr) {
      state.nv_low_latency2 = false;
    }
  }
#endif
#ifdef VK_EXT_present_timing
  if (state.present_timing) {
    state.set_timing_queue_size =
        reinterpret_cast<PFN_vkSetSwapchainPresentTimingQueueSizeEXT>(
            get_device_proc_addr(device,
                                 "vkSetSwapchainPresentTimingQueueSizeEXT"));
    state.get_timing_properties =
        reinterpret_cast<PFN_vkGetSwapchainTimingPropertiesEXT>(
            get_device_proc_addr(device, "vkGetSwapchainTimingPropertiesEXT"));
    state.get_time_domain_properties =
        reinterpret_cast<PFN_vkGetSwapchainTimeDomainPropertiesEXT>(
            get_device_proc_addr(device,
                                 "vkGetSwapchainTimeDomainPropertiesEXT"));
    state.get_past_presentation_timing =
        reinterpret_cast<PFN_vkGetPastPresentationTimingEXT>(
            get_device_proc_addr(device, "vkGetPastPresentationTimingEXT"));
    state.get_calibrated_timestamps =
        reinterpret_cast<PFN_vkGetCalibratedTimestampsKHR>(
            get_device_proc_addr(device, "vkGetCalibratedTimestampsKHR"));
    if (state.get_calibrated_timestamps == nullptr) {
      state.get_calibrated_timestamps =
          reinterpret_cast<PFN_vkGetCalibratedTimestampsKHR>(
              get_device_proc_addr(device, "vkGetCalibratedTimestampsEXT"));
    }
    if (state.set_timing_queue_size == nullptr ||
        state.get_time_domain_properties == nullptr ||
        state.get_past_presentation_timing == nullptr) {
      state.present_timing = false;
    }
  }
#endif

  const char* wait_mode =
      state.present_wait2 ? "v2" : (state.present_wait1 ? "v1" : "off");
  const char* vendor_mode =
      state.anti_lag ? "amd_anti_lag"
                     : (state.nv_low_latency2 ? "nv_low_latency2" : "none");
  std::fprintf(
      stderr,
      "  [vulkan] present pacing: wait=%s max_in_flight=%u vendor=%s "
      "present_timing=%u fifo_latest_ready=%u timeout_ms=%u\n",
      wait_mode, config_.max_frames_in_flight, vendor_mode,
      state.present_timing ? 1U : 0U, state.fifo_latest_ready ? 1U : 0U,
      config_.wait_timeout_ms);

  std::lock_guard<std::mutex> lock(mutex_);
  DeviceState* existing = FindDeviceLocked(device);
  if (existing != nullptr) {
    *existing = state;
  } else {
    devices_.push_back(state);
  }
}

void VulkanPresentPacing::DestroyDevice(VkDevice device) {
  std::lock_guard<std::mutex> lock(mutex_);
  const DeviceState* dev = FindDeviceLocked(device);
  for (auto it = swapchains_.begin(); it != swapchains_.end();) {
    if (it->device == device) {
      EmitTimingWindowLocked(&(*it), true);
      DestroySwapchainResourcesLocked(dev, &(*it));
      it = swapchains_.erase(it);
    } else {
      ++it;
    }
  }
  devices_.erase(
      std::remove_if(devices_.begin(), devices_.end(),
                     [device](const DeviceState& d) {
                       return d.device == device;
                     }),
      devices_.end());
}

void VulkanPresentPacing::PrepareSwapchainCreateInfo(
    VkDevice device, VkSwapchainCreateInfoKHR* create_info,
    SwapchainPacingSetup* out) const {
  if (out == nullptr) {
    return;
  }
  *out = SwapchainPacingSetup{};
  if (create_info == nullptr || device == VK_NULL_HANDLE) {
    return;
  }

  DeviceState dev_copy{};
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const DeviceState* dev = FindDeviceLocked(device);
    if (dev == nullptr) {
      return;
    }
    dev_copy = *dev;
  }

  if ((dev_copy.present_id2 || dev_copy.present_wait2 ||
       dev_copy.present_timing) &&
      dev_copy.get_surface_capabilities2 != nullptr &&
      dev_copy.physical_device != VK_NULL_HANDLE &&
      create_info->surface != VK_NULL_HANDLE) {
    VkPhysicalDeviceSurfaceInfo2KHR surface_info{};
    surface_info.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SURFACE_INFO_2_KHR;
    surface_info.surface = create_info->surface;

    VkSurfaceCapabilities2KHR caps2{};
    caps2.sType = VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_2_KHR;
    void* cap_chain = nullptr;

#ifdef VK_KHR_present_id2
    VkSurfaceCapabilitiesPresentId2KHR id2_caps{};
    id2_caps.sType = VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_PRESENT_ID_2_KHR;
    if (dev_copy.present_id2) {
      id2_caps.pNext = cap_chain;
      cap_chain = &id2_caps;
    }
#endif
#ifdef VK_KHR_present_wait2
    VkSurfaceCapabilitiesPresentWait2KHR wait2_caps{};
    wait2_caps.sType =
        VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_PRESENT_WAIT_2_KHR;
    if (dev_copy.present_wait2) {
      wait2_caps.pNext = cap_chain;
      cap_chain = &wait2_caps;
    }
#endif
#ifdef VK_EXT_present_timing
    VkPresentTimingSurfaceCapabilitiesEXT timing_caps{};
    timing_caps.sType =
        VK_STRUCTURE_TYPE_PRESENT_TIMING_SURFACE_CAPABILITIES_EXT;
    if (dev_copy.present_timing) {
      timing_caps.pNext = cap_chain;
      cap_chain = &timing_caps;
    }
#endif

    if (cap_chain != nullptr) {
      caps2.pNext = cap_chain;
      if (dev_copy.get_surface_capabilities2(dev_copy.physical_device,
                                             &surface_info,
                                             &caps2) == VK_SUCCESS) {
#ifdef VK_KHR_present_id2
        if (dev_copy.present_id2 && id2_caps.presentId2Supported == VK_TRUE) {
          out->use_present_id2 = true;
          create_info->flags |= VK_SWAPCHAIN_CREATE_PRESENT_ID_2_BIT_KHR;
#ifdef VK_KHR_present_wait2
          if (dev_copy.present_wait2 &&
              wait2_caps.presentWait2Supported == VK_TRUE &&
              config_.max_frames_in_flight > 0) {
            out->use_present_wait2 = true;
            create_info->flags |= VK_SWAPCHAIN_CREATE_PRESENT_WAIT_2_BIT_KHR;
          }
#endif
#ifdef VK_EXT_present_timing
          if (dev_copy.present_timing &&
              timing_caps.presentTimingSupported == VK_TRUE &&
              config_.timing_trace) {
            constexpr std::uint32_t kDesiredStages =
                VK_PRESENT_STAGE_QUEUE_OPERATIONS_END_BIT_EXT |
                VK_PRESENT_STAGE_REQUEST_DEQUEUED_BIT_EXT |
                VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT |
                VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_VISIBLE_BIT_EXT;
            out->timing_stage_queries =
                timing_caps.presentStageQueries & kDesiredStages;
            if (out->timing_stage_queries != 0) {
              out->use_present_timing = true;
              create_info->flags |= VK_SWAPCHAIN_CREATE_PRESENT_TIMING_BIT_EXT;
            }
          }
#endif
        }
#endif
      }
    }
  }

  if (!out->use_present_id2 && dev_copy.present_id1) {
    out->use_present_id1 = true;
    out->use_present_wait1 =
        dev_copy.present_wait1 && config_.max_frames_in_flight > 0;
  }

  out->use_anti_lag = dev_copy.anti_lag;
#ifdef VK_NV_low_latency2
  if (dev_copy.nv_low_latency2 &&
      (out->use_present_id2 || out->use_present_id1)) {
    out->use_nv_low_latency2 = true;
    if (!HasStructInChain(
            create_info->pNext,
            VK_STRUCTURE_TYPE_SWAPCHAIN_LATENCY_CREATE_INFO_NV)) {
      out->nv_latency_info.sType =
          VK_STRUCTURE_TYPE_SWAPCHAIN_LATENCY_CREATE_INFO_NV;
      out->nv_latency_info.pNext = create_info->pNext;
      out->nv_latency_info.latencyModeEnable = VK_TRUE;
      create_info->pNext = &out->nv_latency_info;
    }
  }
#endif
}

void VulkanPresentPacing::RegisterSwapchain(VkDevice device,
                                            VkSwapchainKHR swapchain,
                                            const SwapchainPacingSetup& setup) {
  if (device == VK_NULL_HANDLE || swapchain == VK_NULL_HANDLE) {
    return;
  }

  DeviceState dev_copy{};
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const DeviceState* dev = FindDeviceLocked(device);
    if (dev == nullptr) {
      return;
    }
    dev_copy = *dev;
  }

  SwapchainState sc{};
  sc.device = device;
  sc.swapchain = swapchain;
  sc.setup = setup;

#ifdef VK_NV_low_latency2
  if (sc.setup.use_nv_low_latency2 && dev_copy.nv_low_latency2) {
    VkLatencySleepModeInfoNV sleep_mode{};
    sleep_mode.sType = VK_STRUCTURE_TYPE_LATENCY_SLEEP_MODE_INFO_NV;
    sleep_mode.lowLatencyMode = VK_TRUE;
    sleep_mode.lowLatencyBoost = VK_FALSE;
    sleep_mode.minimumIntervalUs = 0;
    if (dev_copy.set_latency_sleep_mode_nv(device, swapchain, &sleep_mode) ==
        VK_SUCCESS) {
      VkSemaphoreTypeCreateInfo type_info{};
      type_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
      type_info.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
      type_info.initialValue = 0;
      VkSemaphoreCreateInfo sem_info{};
      sem_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
      sem_info.pNext = &type_info;
      if (dev_copy.create_semaphore(device, &sem_info, nullptr,
                                    &sc.nv_timeline_semaphore) != VK_SUCCESS) {
        sc.nv_timeline_semaphore = VK_NULL_HANDLE;
      }
    }
  }
#endif

#ifdef VK_EXT_present_timing
  if (sc.setup.use_present_timing && dev_copy.present_timing) {
    if (dev_copy.set_timing_queue_size(device, swapchain, 64) != VK_SUCCESS) {
      sc.setup.use_present_timing = false;
    } else {
      VkTimeDomainKHR domains[16]{};
      std::uint64_t domain_ids[16]{};
      VkSwapchainTimeDomainPropertiesEXT domain_props{};
      domain_props.sType =
          VK_STRUCTURE_TYPE_SWAPCHAIN_TIME_DOMAIN_PROPERTIES_EXT;
      domain_props.timeDomainCount = 16;
      domain_props.pTimeDomains = domains;
      domain_props.pTimeDomainIds = domain_ids;
      std::uint64_t domains_counter = 0;
      const VkResult dom_res = dev_copy.get_time_domain_properties(
          device, swapchain, &domain_props, &domains_counter);
      if ((dom_res == VK_SUCCESS || dom_res == VK_INCOMPLETE) &&
          domain_props.timeDomainCount > 0) {
        const std::uint32_t count =
            std::min<std::uint32_t>(domain_props.timeDomainCount, 16);
        std::uint32_t chosen = 0;
        bool found_monotonic = false;
        for (std::uint32_t i = 0; i < count; ++i) {
          if (domains[i] == VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR) {
            chosen = i;
            found_monotonic = true;
            sc.use_monotonic_raw = false;
            sc.host_clock_correlated = true;
            break;
          }
        }
        if (!found_monotonic) {
          for (std::uint32_t i = 0; i < count; ++i) {
            if (domains[i] == VK_TIME_DOMAIN_CLOCK_MONOTONIC_RAW_KHR) {
              chosen = i;
              found_monotonic = true;
              sc.use_monotonic_raw = true;
              sc.host_clock_correlated = true;
              break;
            }
          }
        }
        if (found_monotonic) {
          sc.scanout_calibrated = true;
          sc.queue_end_calibrated = true;
          sc.scanout_to_monotonic_offset_ns = 0;
          sc.queue_end_to_monotonic_offset_ns = 0;
        } else {
          sc.host_clock_correlated = false;
          sc.use_monotonic_raw = false;
          if ((domains[chosen] == VK_TIME_DOMAIN_PRESENT_STAGE_LOCAL_EXT ||
               domains[chosen] == VK_TIME_DOMAIN_SWAPCHAIN_LOCAL_EXT) &&
              dev_copy.get_calibrated_timestamps != nullptr) {
            const VkPresentStageFlagsEXT scanout_stage =
                (sc.setup.timing_stage_queries &
                 VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT) != 0
                    ? VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT
                    : VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_VISIBLE_BIT_EXT;
            if ((sc.setup.timing_stage_queries & scanout_stage) != 0) {
              sc.scanout_calibrated = CalibrateStageToMonotonic(
                  dev_copy.get_calibrated_timestamps, device, swapchain,
                  domains[chosen], domain_ids[chosen], scanout_stage,
                  &sc.scanout_to_monotonic_offset_ns);
            }
            if ((sc.setup.timing_stage_queries &
                 VK_PRESENT_STAGE_QUEUE_OPERATIONS_END_BIT_EXT) != 0) {
              sc.queue_end_calibrated = CalibrateStageToMonotonic(
                  dev_copy.get_calibrated_timestamps, device, swapchain,
                  domains[chosen], domain_ids[chosen],
                  VK_PRESENT_STAGE_QUEUE_OPERATIONS_END_BIT_EXT,
                  &sc.queue_end_to_monotonic_offset_ns);
            }
          }
        }
        sc.timing_domain_id = domain_ids[chosen];

        std::uint64_t refresh_ns = 0;
        if (dev_copy.get_timing_properties != nullptr) {
          VkSwapchainTimingPropertiesEXT timing_props{};
          timing_props.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_TIMING_PROPERTIES_EXT;
          std::uint64_t props_counter = 0;
          if (dev_copy.get_timing_properties(device, swapchain, &timing_props,
                                             &props_counter) == VK_SUCCESS) {
            refresh_ns = timing_props.refreshDuration;
          }
        }
        std::fprintf(
            stderr,
            "  [vulkan] present timing enabled: domain=%s stages=0x%x "
            "refresh_us=%llu calibrated_scanout=%d offset_ms=%.2f\n",
            TimeDomainName(domains[chosen]), sc.setup.timing_stage_queries,
            static_cast<unsigned long long>(refresh_ns / 1000ULL),
            sc.scanout_calibrated ? 1 : 0,
            static_cast<double>(sc.scanout_to_monotonic_offset_ns) /
                1000000.0);
      } else {
        sc.setup.use_present_timing = false;
      }
    }
  }
#endif

  std::lock_guard<std::mutex> lock(mutex_);
  const DeviceState* dev = FindDeviceLocked(device);
  SwapchainState* existing = FindSwapchainLocked(device, swapchain);
  if (existing != nullptr) {
    DestroySwapchainResourcesLocked(dev, existing);
    *existing = std::move(sc);
  } else {
    swapchains_.push_back(std::move(sc));
  }
}

void VulkanPresentPacing::DestroySwapchain(VkDevice device,
                                           VkSwapchainKHR swapchain) {
  std::lock_guard<std::mutex> lock(mutex_);
  const DeviceState* dev = FindDeviceLocked(device);
  for (auto it = swapchains_.begin(); it != swapchains_.end(); ++it) {
    if (it->device == device && it->swapchain == swapchain) {
      EmitTimingWindowLocked(&(*it), true);
      DestroySwapchainResourcesLocked(dev, &(*it));
      swapchains_.erase(it);
      return;
    }
  }
}

void VulkanPresentPacing::BeforeAcquireNextImage(VkDevice device,
                                                 VkSwapchainKHR swapchain) {
  if (device == VK_NULL_HANDLE || swapchain == VK_NULL_HANDLE) {
    return;
  }

  DeviceState dev_copy{};
  SwapchainPacingSetup setup{};
  std::uint64_t last_presented_id = 0;
  std::uint64_t last_waited_id = 0;
  std::uint64_t next_present_id = 1;
  VkSemaphore nv_sem = VK_NULL_HANDLE;
  std::uint64_t nv_sleep_val = 0;
  bool use_monotonic_raw = false;

  {
    std::lock_guard<std::mutex> lock(mutex_);
    const DeviceState* dev = FindDeviceLocked(device);
    SwapchainState* sc = FindSwapchainLocked(device, swapchain);
    if (dev == nullptr || sc == nullptr) {
      return;
    }
    dev_copy = *dev;
    setup = sc->setup;
    last_presented_id = sc->last_presented_id;
    last_waited_id = sc->last_waited_id;
    next_present_id = sc->next_present_id;
    nv_sem = sc->nv_timeline_semaphore;
    use_monotonic_raw = sc->use_monotonic_raw;
    if (setup.use_nv_low_latency2 && nv_sem != VK_NULL_HANDLE) {
      nv_sleep_val = ++sc->nv_sleep_value;
    }
  }

  // 1. Platform-neutral present_wait frame-in-flight pacing (unlocked).
  std::uint64_t waited_target_id = 0;
  std::uint64_t wait_duration_ns = 0;
  bool timed_out = false;
  if (config_.max_frames_in_flight > 0 &&
      last_presented_id >= config_.max_frames_in_flight) {
    const std::uint64_t target_id =
        last_presented_id - (config_.max_frames_in_flight - 1);
    if (target_id > last_waited_id) {
      const std::uint64_t wait_start_ns = ClockNanos(use_monotonic_raw);
      VkResult wait_res = VK_NOT_READY;
      bool called = false;
#ifdef VK_KHR_present_wait2
      if (setup.use_present_wait2 && dev_copy.wait_for_present2 != nullptr) {
        VkPresentWait2InfoKHR wait_info{};
        wait_info.sType = VK_STRUCTURE_TYPE_PRESENT_WAIT_2_INFO_KHR;
        wait_info.presentId = target_id;
        wait_info.timeout = config_.wait_timeout_ns;
        wait_res =
            dev_copy.wait_for_present2(device, swapchain, &wait_info);
        called = true;
      }
#endif
#ifdef VK_KHR_present_wait
      if (!called && setup.use_present_wait1 &&
          dev_copy.wait_for_present != nullptr) {
        wait_res = dev_copy.wait_for_present(device, swapchain, target_id,
                                             config_.wait_timeout_ns);
        called = true;
      }
#endif
      if (called) {
        wait_duration_ns = ClockNanos(use_monotonic_raw) - wait_start_ns;
        if (wait_res == VK_SUCCESS) {
          waited_target_id = target_id;
        } else if (wait_res == VK_TIMEOUT) {
          timed_out = true;
        }
      }
    }
  }

  // 2. AMD Anti-Lag input-stage notification (unlocked).
#ifdef VK_AMD_anti_lag
  if (setup.use_anti_lag && dev_copy.anti_lag_update != nullptr) {
    VkAntiLagPresentationInfoAMD info{};
    info.sType = VK_STRUCTURE_TYPE_ANTI_LAG_PRESENTATION_INFO_AMD;
    info.stage = VK_ANTI_LAG_STAGE_INPUT_AMD;
    info.frameIndex = next_present_id;
    VkAntiLagDataAMD data{};
    data.sType = VK_STRUCTURE_TYPE_ANTI_LAG_DATA_AMD;
    data.mode = VK_ANTI_LAG_MODE_ON_AMD;
    data.maxFPS = 0;
    data.pPresentationInfo = &info;
    dev_copy.anti_lag_update(device, &data);
  }
#endif

  // 3. NVIDIA Reflex (VK_NV_low_latency2) sleep + simulation marker (unlocked).
#ifdef VK_NV_low_latency2
  if (setup.use_nv_low_latency2 && dev_copy.latency_sleep_nv != nullptr) {
    if (nv_sem != VK_NULL_HANDLE && dev_copy.wait_semaphores != nullptr) {
      VkLatencySleepInfoNV sleep_info{};
      sleep_info.sType = VK_STRUCTURE_TYPE_LATENCY_SLEEP_INFO_NV;
      sleep_info.signalSemaphore = nv_sem;
      sleep_info.value = nv_sleep_val;
      if (dev_copy.latency_sleep_nv(device, swapchain, &sleep_info) ==
          VK_SUCCESS) {
        VkSemaphoreWaitInfo wait_info{};
        wait_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO;
        wait_info.semaphoreCount = 1;
        wait_info.pSemaphores = &nv_sem;
        wait_info.pValues = &nv_sleep_val;
        (void)dev_copy.wait_semaphores(device, &wait_info,
                                       config_.wait_timeout_ns);
      }
    }
    if (dev_copy.set_latency_marker_nv != nullptr) {
      VkSetLatencyMarkerInfoNV marker{};
      marker.sType = VK_STRUCTURE_TYPE_SET_LATENCY_MARKER_INFO_NV;
      marker.presentID = next_present_id;
      marker.marker = VK_LATENCY_MARKER_SIMULATION_START_NV;
      dev_copy.set_latency_marker_nv(device, swapchain, &marker);
    }
  }
#endif

  const std::uint64_t acquire_ns = ClockNanos(use_monotonic_raw);
  std::lock_guard<std::mutex> lock(mutex_);
  SwapchainState* sc = FindSwapchainLocked(device, swapchain);
  if (sc == nullptr) {
    return;
  }
  sc->pending_acquire_ns = acquire_ns;
  if (waited_target_id > sc->last_waited_id) {
    sc->last_waited_id = waited_target_id;
  }
  if (wait_duration_ns > 0) {
    sc->window.wait_durations_ns.push_back(wait_duration_ns);
    sc->cumulative.wait_durations_ns.push_back(wait_duration_ns);
  }
  if (timed_out) {
    ++sc->wait_timeouts_total;
    ++sc->window.wait_timeouts;
    ++sc->cumulative.wait_timeouts;
  }
}

VkResult VulkanPresentPacing::QueuePresent(VkQueue queue, VkDevice device,
                                           const VkPresentInfoKHR* present_info,
                                           PFN_vkQueuePresentKHR host_present) {
  if (host_present == nullptr) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  if (present_info == nullptr || present_info->swapchainCount == 0 ||
      present_info->pSwapchains == nullptr || device == VK_NULL_HANDLE) {
    return host_present(queue, present_info);
  }

  const std::uint32_t sc_count = present_info->swapchainCount;
  std::uint64_t stack_ids[kMaxPresentSwapchainsOnStack]{};
  std::vector<std::uint64_t> heap_ids;
  std::uint64_t* present_ids = stack_ids;
  if (sc_count > kMaxPresentSwapchainsOnStack) {
    heap_ids.assign(sc_count, 0);
    present_ids = heap_ids.data();
  }

#ifdef VK_EXT_present_timing
  VkPresentTimingInfoEXT stack_timing_infos[kMaxPresentSwapchainsOnStack]{};
  std::vector<VkPresentTimingInfoEXT> heap_timing_infos;
  VkPresentTimingInfoEXT* timing_infos = stack_timing_infos;
  if (sc_count > kMaxPresentSwapchainsOnStack) {
    heap_timing_infos.resize(sc_count);
    timing_infos = heap_timing_infos.data();
  }
#endif

  DeviceState dev_copy{};
  bool any_id2 = false;
  bool any_id1 = false;
  bool any_timing = false;
  bool any_anti_lag = false;
  bool any_nv = false;
  std::uint64_t first_present_id = 0;
  VkSwapchainKHR first_swapchain = present_info->pSwapchains[0];

  {
    std::lock_guard<std::mutex> lock(mutex_);
    const DeviceState* dev = FindDeviceLocked(device);
    if (dev == nullptr) {
      return host_present(queue, present_info);
    }
    dev_copy = *dev;
    for (std::uint32_t i = 0; i < sc_count; ++i) {
      SwapchainState* sc =
          FindSwapchainLocked(device, present_info->pSwapchains[i]);
      if (sc == nullptr) {
        continue;
      }
      const std::uint64_t pid = sc->next_present_id++;
      present_ids[i] = pid;
      if (first_present_id == 0) {
        first_present_id = pid;
      }
      const std::uint64_t submit_ns = ClockNanos(sc->use_monotonic_raw);
      sc->ring[pid % kInFlightRingSize] =
          PresentRecord{pid, sc->pending_acquire_ns, submit_ns};
      sc->pending_acquire_ns = 0;

      if (sc->setup.use_present_id2) any_id2 = true;
      if (sc->setup.use_present_id1) any_id1 = true;
      if (sc->setup.use_anti_lag) any_anti_lag = true;
      if (sc->setup.use_nv_low_latency2) any_nv = true;
#ifdef VK_EXT_present_timing
      if (sc->setup.use_present_timing &&
          sc->setup.timing_stage_queries != 0) {
        any_timing = true;
        timing_infos[i].sType = VK_STRUCTURE_TYPE_PRESENT_TIMING_INFO_EXT;
        timing_infos[i].pNext = nullptr;
        timing_infos[i].flags = 0;
        timing_infos[i].targetTime = 0;
        timing_infos[i].timeDomainId = sc->timing_domain_id;
        timing_infos[i].presentStageQueries = sc->setup.timing_stage_queries;
        timing_infos[i].targetTimeDomainPresentStage = 0;
      }
#endif
    }
  }

  VkPresentInfoKHR modified_info = *present_info;
  const void* next_chain = present_info->pNext;

#ifdef VK_KHR_present_id2
  VkPresentId2KHR id2_info{};
  if (any_id2 &&
      !HasStructInChain(next_chain, VK_STRUCTURE_TYPE_PRESENT_ID_2_KHR)) {
    id2_info.sType = VK_STRUCTURE_TYPE_PRESENT_ID_2_KHR;
    id2_info.pNext = next_chain;
    id2_info.swapchainCount = sc_count;
    id2_info.pPresentIds = present_ids;
    next_chain = &id2_info;
  }
#endif
#ifdef VK_KHR_present_id
  VkPresentIdKHR id1_info{};
  if (!any_id2 && any_id1 &&
      !HasStructInChain(next_chain, VK_STRUCTURE_TYPE_PRESENT_ID_KHR)) {
    id1_info.sType = VK_STRUCTURE_TYPE_PRESENT_ID_KHR;
    id1_info.pNext = next_chain;
    id1_info.swapchainCount = sc_count;
    id1_info.pPresentIds = present_ids;
    next_chain = &id1_info;
  }
#endif
#ifdef VK_EXT_present_timing
  VkPresentTimingsInfoEXT timings_info{};
  if (any_timing &&
      !HasStructInChain(next_chain, VK_STRUCTURE_TYPE_PRESENT_TIMINGS_INFO_EXT)) {
    timings_info.sType = VK_STRUCTURE_TYPE_PRESENT_TIMINGS_INFO_EXT;
    timings_info.pNext = next_chain;
    timings_info.swapchainCount = sc_count;
    timings_info.pTimingInfos = timing_infos;
    next_chain = &timings_info;
  }
#endif
  modified_info.pNext = next_chain;

#ifdef VK_AMD_anti_lag
  if (any_anti_lag && dev_copy.anti_lag_update != nullptr &&
      first_present_id != 0) {
    VkAntiLagPresentationInfoAMD info{};
    info.sType = VK_STRUCTURE_TYPE_ANTI_LAG_PRESENTATION_INFO_AMD;
    info.stage = VK_ANTI_LAG_STAGE_PRESENT_AMD;
    info.frameIndex = first_present_id;
    VkAntiLagDataAMD data{};
    data.sType = VK_STRUCTURE_TYPE_ANTI_LAG_DATA_AMD;
    data.mode = VK_ANTI_LAG_MODE_ON_AMD;
    data.maxFPS = 0;
    data.pPresentationInfo = &info;
    dev_copy.anti_lag_update(device, &data);
  }
#endif

#ifdef VK_NV_low_latency2
  if (any_nv && dev_copy.set_latency_marker_nv != nullptr &&
      first_present_id != 0 && first_swapchain != VK_NULL_HANDLE) {
    VkSetLatencyMarkerInfoNV marker{};
    marker.sType = VK_STRUCTURE_TYPE_SET_LATENCY_MARKER_INFO_NV;
    marker.presentID = first_present_id;
    marker.marker = VK_LATENCY_MARKER_PRESENT_START_NV;
    dev_copy.set_latency_marker_nv(device, first_swapchain, &marker);
  }
#endif

  const VkResult result = host_present(queue, &modified_info);

#ifdef VK_NV_low_latency2
  if (any_nv && dev_copy.set_latency_marker_nv != nullptr &&
      first_present_id != 0 && first_swapchain != VK_NULL_HANDLE) {
    VkSetLatencyMarkerInfoNV marker{};
    marker.sType = VK_STRUCTURE_TYPE_SET_LATENCY_MARKER_INFO_NV;
    marker.presentID = first_present_id;
    marker.marker = VK_LATENCY_MARKER_PRESENT_END_NV;
    dev_copy.set_latency_marker_nv(device, first_swapchain, &marker);
  }
#endif

  if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR) {
    return result;
  }

#ifdef VK_EXT_present_timing
  struct ParsedTimingSample {
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    std::uint64_t present_id = 0;
    std::uint64_t queue_end_ns = 0;
    std::uint64_t scanout_ns = 0;
    bool monotonic_domain = false;
  };
  std::vector<ParsedTimingSample> collected_samples;
  if (any_timing && dev_copy.get_past_presentation_timing != nullptr) {
    constexpr std::uint32_t kBatchSize = 16;
    constexpr std::uint32_t kMaxStages = 4;
    for (std::uint32_t s = 0; s < sc_count; ++s) {
      if (timing_infos[s].presentStageQueries == 0) {
        continue;
      }
      const VkSwapchainKHR sc_handle = present_info->pSwapchains[s];
      VkPastPresentationTimingInfoEXT query_info{};
      query_info.sType = VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_INFO_EXT;
      query_info.flags =
          VK_PAST_PRESENTATION_TIMING_ALLOW_PARTIAL_RESULTS_BIT_EXT |
          VK_PAST_PRESENTATION_TIMING_ALLOW_OUT_OF_ORDER_RESULTS_BIT_EXT;
      query_info.swapchain = sc_handle;

      for (int iter = 0; iter < 4; ++iter) {
        VkPresentStageTimeEXT stage_storage[kBatchSize][kMaxStages]{};
        VkPastPresentationTimingEXT reports[kBatchSize]{};
        for (std::uint32_t r = 0; r < kBatchSize; ++r) {
          reports[r].sType = VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_EXT;
          reports[r].presentStageCount = kMaxStages;
          reports[r].pPresentStages = stage_storage[r];
        }
        VkPastPresentationTimingPropertiesEXT props{};
        props.sType =
            VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_PROPERTIES_EXT;
        props.presentationTimingCount = kBatchSize;
        props.pPresentationTimings = reports;

        const VkResult timing_res = dev_copy.get_past_presentation_timing(
            device, &query_info, &props);
        if (timing_res != VK_SUCCESS && timing_res != VK_INCOMPLETE) {
          break;
        }
        const std::uint32_t report_count =
            std::min<std::uint32_t>(props.presentationTimingCount, kBatchSize);
        for (std::uint32_t r = 0; r < report_count; ++r) {
          const VkPastPresentationTimingEXT& rep = reports[r];
          const std::uint32_t stage_count =
              std::min<std::uint32_t>(rep.presentStageCount, kMaxStages);
          std::uint64_t queue_end_ns = 0;
          std::uint64_t first_pixel_out_ns = 0;
          std::uint64_t first_pixel_vis_ns = 0;
          for (std::uint32_t k = 0; k < stage_count; ++k) {
            const VkPresentStageFlagsEXT st = rep.pPresentStages[k].stage;
            const std::uint64_t t = rep.pPresentStages[k].time;
            if ((st & VK_PRESENT_STAGE_QUEUE_OPERATIONS_END_BIT_EXT) != 0) {
              queue_end_ns = t;
            }
            if ((st & VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT) != 0) {
              first_pixel_out_ns = t;
            }
            if ((st & VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_VISIBLE_BIT_EXT) !=
                0) {
              first_pixel_vis_ns = t;
            }
          }
          const std::uint64_t scanout_ns =
              first_pixel_out_ns != 0 ? first_pixel_out_ns : first_pixel_vis_ns;
          if (rep.presentId != 0 && (scanout_ns != 0 || queue_end_ns != 0)) {
            ParsedTimingSample sample{};
            sample.swapchain = sc_handle;
            sample.present_id = rep.presentId;
            sample.queue_end_ns = queue_end_ns;
            sample.scanout_ns = scanout_ns;
            sample.monotonic_domain =
                rep.timeDomain == VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR ||
                rep.timeDomain == VK_TIME_DOMAIN_CLOCK_MONOTONIC_RAW_KHR;
            collected_samples.push_back(sample);
          }
        }
        if (timing_res != VK_INCOMPLETE || report_count == 0) {
          break;
        }
      }
    }
  }
#endif

  std::lock_guard<std::mutex> lock(mutex_);
  for (std::uint32_t i = 0; i < sc_count; ++i) {
    if (present_ids[i] == 0) {
      continue;
    }
    SwapchainState* sc =
        FindSwapchainLocked(device, present_info->pSwapchains[i]);
    if (sc != nullptr && present_ids[i] > sc->last_presented_id) {
      sc->last_presented_id = present_ids[i];
    }
  }

#ifdef VK_EXT_present_timing
  for (const auto& sample : collected_samples) {
    SwapchainState* sc = FindSwapchainLocked(device, sample.swapchain);
    if (sc == nullptr) {
      continue;
    }
    const PresentRecord& rec = sc->ring[sample.present_id % kInFlightRingSize];
    if (rec.present_id != sample.present_id || rec.submit_ns == 0) {
      continue;
    }

    std::uint64_t scanout_mono = 0;
    if (sample.scanout_ns != 0) {
      if (sc->host_clock_correlated && sample.monotonic_domain) {
        scanout_mono = sample.scanout_ns;
      } else if (sc->scanout_calibrated) {
        const std::int64_t adjusted =
            static_cast<std::int64_t>(sample.scanout_ns) +
            sc->scanout_to_monotonic_offset_ns;
        if (adjusted > 0) {
          scanout_mono = static_cast<std::uint64_t>(adjusted);
        }
      }
    }

    std::uint64_t queue_end_mono = 0;
    if (sample.queue_end_ns != 0) {
      if (sc->host_clock_correlated && sample.monotonic_domain) {
        queue_end_mono = sample.queue_end_ns;
      } else if (sc->queue_end_calibrated) {
        const std::int64_t adjusted =
            static_cast<std::int64_t>(sample.queue_end_ns) +
            sc->queue_end_to_monotonic_offset_ns;
        if (adjusted > 0) {
          queue_end_mono = static_cast<std::uint64_t>(adjusted);
        }
      }
    }

    if (scanout_mono == 0 && queue_end_mono == 0) {
      continue;
    }
    if (sc->window.window_start_ns == 0) {
      sc->window.window_start_ns = rec.submit_ns;
    }
    constexpr std::uint64_t kMaxSaneLatencyNs = 5000000000ULL;
    if (scanout_mono > rec.submit_ns &&
        scanout_mono - rec.submit_ns < kMaxSaneLatencyNs) {
      const std::uint64_t delta = scanout_mono - rec.submit_ns;
      sc->window.submit_to_scanout_ns.push_back(delta);
      sc->cumulative.submit_to_scanout_ns.push_back(delta);
    }
    if (rec.acquire_ns != 0 && scanout_mono > rec.acquire_ns &&
        scanout_mono - rec.acquire_ns < kMaxSaneLatencyNs) {
      const std::uint64_t delta = scanout_mono - rec.acquire_ns;
      sc->window.acquire_to_scanout_ns.push_back(delta);
      sc->cumulative.acquire_to_scanout_ns.push_back(delta);
    }
    if (queue_end_mono > rec.submit_ns &&
        queue_end_mono - rec.submit_ns < kMaxSaneLatencyNs) {
      const std::uint64_t delta = queue_end_mono - rec.submit_ns;
      sc->window.submit_to_queue_end_ns.push_back(delta);
      sc->cumulative.submit_to_queue_end_ns.push_back(delta);
    }
  }
  for (std::uint32_t i = 0; i < sc_count; ++i) {
    SwapchainState* sc =
        FindSwapchainLocked(device, present_info->pSwapchains[i]);
    if (sc != nullptr) {
      EmitTimingWindowLocked(sc, false);
    }
  }
#endif

  return result;
}

bool VulkanPresentPacing::GetSwapchainDiagnostics(
    VkDevice device, VkSwapchainKHR swapchain,
    SwapchainDiagnostics* out) const {
  if (out == nullptr) {
    return false;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  const SwapchainState* sc = FindSwapchainLocked(device, swapchain);
  if (sc == nullptr) {
    return false;
  }
  out->next_present_id = sc->next_present_id;
  out->last_presented_id = sc->last_presented_id;
  out->last_waited_id = sc->last_waited_id;
  out->wait_timeouts = sc->wait_timeouts_total;
  out->timing_samples = sc->cumulative.submit_to_scanout_ns.size();
  out->submit_to_scanout_p50_ms =
      PercentileMs(sc->cumulative.submit_to_scanout_ns, 0.50);
  out->submit_to_scanout_p95_ms =
      PercentileMs(sc->cumulative.submit_to_scanout_ns, 0.95);
  out->submit_to_scanout_p99_ms =
      PercentileMs(sc->cumulative.submit_to_scanout_ns, 0.99);
  out->acquire_to_scanout_p50_ms =
      PercentileMs(sc->cumulative.acquire_to_scanout_ns, 0.50);
  out->acquire_to_scanout_p99_ms =
      PercentileMs(sc->cumulative.acquire_to_scanout_ns, 0.99);
  out->queue_end_p50_ms =
      PercentileMs(sc->cumulative.submit_to_queue_end_ns, 0.50);
  return true;
}

VulkanPresentPacing::DeviceState* VulkanPresentPacing::FindDeviceLocked(
    VkDevice device) {
  for (auto& d : devices_) {
    if (d.device == device) {
      return &d;
    }
  }
  return nullptr;
}

const VulkanPresentPacing::DeviceState* VulkanPresentPacing::FindDeviceLocked(
    VkDevice device) const {
  for (const auto& d : devices_) {
    if (d.device == device) {
      return &d;
    }
  }
  return nullptr;
}

VulkanPresentPacing::SwapchainState* VulkanPresentPacing::FindSwapchainLocked(
    VkDevice device, VkSwapchainKHR swapchain) {
  for (auto& sc : swapchains_) {
    if (sc.device == device && sc.swapchain == swapchain) {
      return &sc;
    }
  }
  return nullptr;
}

const VulkanPresentPacing::SwapchainState*
VulkanPresentPacing::FindSwapchainLocked(VkDevice device,
                                         VkSwapchainKHR swapchain) const {
  for (const auto& sc : swapchains_) {
    if (sc.device == device && sc.swapchain == swapchain) {
      return &sc;
    }
  }
  return nullptr;
}

void VulkanPresentPacing::DestroySwapchainResourcesLocked(
    const DeviceState* dev, SwapchainState* sc) {
  if (sc == nullptr) {
    return;
  }
#ifdef VK_NV_low_latency2
  if (sc->nv_timeline_semaphore != VK_NULL_HANDLE && dev != nullptr &&
      dev->destroy_semaphore != nullptr) {
    dev->destroy_semaphore(sc->device, sc->nv_timeline_semaphore, nullptr);
  }
  sc->nv_timeline_semaphore = VK_NULL_HANDLE;
#else
  static_cast<void>(dev);
#endif
}

void VulkanPresentPacing::EmitTimingWindowLocked(SwapchainState* sc,
                                                 bool force) {
  if (sc == nullptr || !config_.timing_trace ||
      sc->window.submit_to_scanout_ns.empty()) {
    return;
  }
  const std::uint64_t now_ns = ClockNanos(sc->use_monotonic_raw);
  if (!force && sc->window.window_start_ns != 0 &&
      now_ns > sc->window.window_start_ns &&
      now_ns - sc->window.window_start_ns < 1000000000ULL) {
    return;
  }
  std::fprintf(
      stderr,
      "  [timing] n=%zu submit_to_scanout_ms(p50=%.2f p95=%.2f p99=%.2f "
      "max=%.2f) acquire_to_scanout_ms(p50=%.2f p99=%.2f) "
      "queue_end_ms(p50=%.2f) present_wait_ms(p50=%.2f p99=%.2f) timeouts=%llu\n",
      sc->window.submit_to_scanout_ns.size(),
      PercentileMs(sc->window.submit_to_scanout_ns, 0.50),
      PercentileMs(sc->window.submit_to_scanout_ns, 0.95),
      PercentileMs(sc->window.submit_to_scanout_ns, 0.99),
      MaxMs(sc->window.submit_to_scanout_ns),
      PercentileMs(sc->window.acquire_to_scanout_ns, 0.50),
      PercentileMs(sc->window.acquire_to_scanout_ns, 0.99),
      PercentileMs(sc->window.submit_to_queue_end_ns, 0.50),
      PercentileMs(sc->window.wait_durations_ns, 0.50),
      PercentileMs(sc->window.wait_durations_ns, 0.99),
      static_cast<unsigned long long>(sc->window.wait_timeouts));

  sc->window.window_start_ns = now_ns;
  sc->window.wait_timeouts = 0;
  sc->window.submit_to_scanout_ns.clear();
  sc->window.acquire_to_scanout_ns.clear();
  sc->window.submit_to_queue_end_ns.clear();
  sc->window.wait_durations_ns.clear();
}

}  // namespace mocktail::graphics
