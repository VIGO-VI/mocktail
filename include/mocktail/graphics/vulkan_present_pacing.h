#ifndef MOCKTAIL_GRAPHICS_VULKAN_PRESENT_PACING_H_
#define MOCKTAIL_GRAPHICS_VULKAN_PRESENT_PACING_H_

#include <vulkan/vulkan.h>

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace mocktail::graphics {

// Environment-driven configuration for Vulkan present pacing, cross-vendor
// low-latency hooks, and hardware presentation timing telemetry.
struct PresentPacingConfig {
  // 0 disables present_wait pacing (default); 1..4 caps frames in flight.
  std::uint32_t max_frames_in_flight = 0;
  // Enables vendor low-latency extensions (opt-in: VK_AMD_anti_lag / VK_NV_low_latency2).
  bool vendor_low_latency_enabled = false;
  // Enables VK_EXT_present_timing telemetry and periodic stderr reporting.
  bool timing_trace = false;
  // Bounded timeout for vkWaitForPresent* and NV latency sleep waits.
  std::uint32_t wait_timeout_ms = 100;
  std::uint64_t wait_timeout_ns = 100000000ULL;
};

// Pure parser for unit tests and CachedPresentPacingConfig().
PresentPacingConfig ParsePresentPacingConfig(
    const char* present_pacing_env, const char* max_frames_in_flight_env,
    const char* vendor_low_latency_env, const char* anti_lag_env,
    const char* present_timing_trace_env, const char* trace_fps_env,
    const char* wait_timeout_ms_env);

PresentPacingConfig CachedPresentPacingConfig();

// Stack-scoped storage keeping rewritten VkDeviceCreateInfo extensions and
// feature structs alive until host vkCreateDevice returns.
struct DevicePacingNegotiation {
  DevicePacingNegotiation() = default;
  DevicePacingNegotiation(const DevicePacingNegotiation&) = delete;
  DevicePacingNegotiation& operator=(const DevicePacingNegotiation&) = delete;
  DevicePacingNegotiation(DevicePacingNegotiation&&) = delete;
  DevicePacingNegotiation& operator=(DevicePacingNegotiation&&) = delete;

  VkDeviceCreateInfo host_info{};
  std::vector<std::string> extensions;
  std::vector<const char*> extension_ptrs;

#ifdef VK_KHR_present_id
  VkPhysicalDevicePresentIdFeaturesKHR present_id_features{};
#endif
#ifdef VK_KHR_present_wait
  VkPhysicalDevicePresentWaitFeaturesKHR present_wait_features{};
#endif
#ifdef VK_KHR_present_id2
  VkPhysicalDevicePresentId2FeaturesKHR present_id2_features{};
#endif
#ifdef VK_KHR_present_wait2
  VkPhysicalDevicePresentWait2FeaturesKHR present_wait2_features{};
#endif
#ifdef VK_EXT_present_timing
  VkPhysicalDevicePresentTimingFeaturesEXT present_timing_features{};
#endif
#ifdef VK_AMD_anti_lag
  VkPhysicalDeviceAntiLagFeaturesAMD anti_lag_features{};
#endif
#ifdef VK_KHR_present_mode_fifo_latest_ready
  VkPhysicalDevicePresentModeFifoLatestReadyFeaturesKHR
      fifo_latest_ready_features{};
#endif

  bool present_id1 = false;
  bool present_wait1 = false;
  bool present_id2 = false;
  bool present_wait2 = false;
  bool present_timing = false;
  bool anti_lag = false;
  bool nv_low_latency2 = false;
  bool fifo_latest_ready = false;
};

// Stack-scoped swapchain capability and pNext storage kept alive across host
// vkCreateSwapchainKHR.
struct SwapchainPacingSetup {
  bool use_present_id1 = false;
  bool use_present_id2 = false;
  bool use_present_wait1 = false;
  bool use_present_wait2 = false;
  bool use_present_timing = false;
  bool use_anti_lag = false;
  bool use_nv_low_latency2 = false;
  std::uint32_t timing_stage_queries = 0;
#ifdef VK_NV_low_latency2
  VkSwapchainLatencyCreateInfoNV nv_latency_info{};
#endif
};

// Coordinates frame-in-flight pacing (VK_KHR_present_wait2 /
// VK_KHR_present_wait), vendor low-latency markers/sleep (VK_AMD_anti_lag /
// VK_NV_low_latency2), and hardware scanout telemetry (VK_EXT_present_timing).
class VulkanPresentPacing final {
 public:
  VulkanPresentPacing();
  explicit VulkanPresentPacing(PresentPacingConfig config);
  ~VulkanPresentPacing() = default;

  VulkanPresentPacing(const VulkanPresentPacing&) = delete;
  VulkanPresentPacing& operator=(const VulkanPresentPacing&) = delete;

  const PresentPacingConfig& config() const { return config_; }

  // Inspects physical_device extensions/features and augments out->host_info
  // for swapchain-capable devices without duplicating caller entries.
  void PrepareDeviceCreateInfo(
      VkPhysicalDevice physical_device, const VkDeviceCreateInfo& create_info,
      bool has_surface_capabilities2, bool has_timeline_semaphore,
      PFN_vkEnumerateDeviceExtensionProperties enumerate_device_extensions,
      PFN_vkGetPhysicalDeviceFeatures2 get_physical_device_features2,
      DevicePacingNegotiation* out) const;

  void RegisterDevice(
      VkDevice device, VkPhysicalDevice physical_device,
      const DevicePacingNegotiation& negotiation,
      PFN_vkGetDeviceProcAddr get_device_proc_addr,
      PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR get_surface_capabilities2);

  void DestroyDevice(VkDevice device);

  void PrepareSwapchainCreateInfo(VkDevice device,
                                  VkSwapchainCreateInfoKHR* create_info,
                                  SwapchainPacingSetup* out) const;

  void RegisterSwapchain(VkDevice device, VkSwapchainKHR swapchain,
                         const SwapchainPacingSetup& setup);

  void DestroySwapchain(VkDevice device, VkSwapchainKHR swapchain);

  // Enforces bounded frame-in-flight pacing and notifies vendor input/sleep
  // hooks before calling host vkAcquireNextImage*.
  void BeforeAcquireNextImage(VkDevice device, VkSwapchainKHR swapchain);

  // Attaches present IDs / timing queries, notifies vendor present hooks,
  // executes host_present, and drains completed hardware presentation timings.
  VkResult QueuePresent(VkQueue queue, VkDevice device,
                        const VkPresentInfoKHR* present_info,
                        PFN_vkQueuePresentKHR host_present);

  struct SwapchainDiagnostics {
    std::uint64_t next_present_id = 0;
    std::uint64_t last_presented_id = 0;
    std::uint64_t last_waited_id = 0;
    std::uint64_t wait_timeouts = 0;
    std::uint64_t timing_samples = 0;
    double submit_to_scanout_p50_ms = 0.0;
    double submit_to_scanout_p95_ms = 0.0;
    double submit_to_scanout_p99_ms = 0.0;
    double acquire_to_scanout_p50_ms = 0.0;
    double acquire_to_scanout_p99_ms = 0.0;
    double queue_end_p50_ms = 0.0;
  };

  bool GetSwapchainDiagnostics(VkDevice device, VkSwapchainKHR swapchain,
                               SwapchainDiagnostics* out) const;

 private:
  struct DeviceState;
  struct SwapchainState;

  static constexpr std::size_t kInFlightRingSize = 64;

  struct PresentRecord {
    std::uint64_t present_id = 0;
    std::uint64_t acquire_ns = 0;
    std::uint64_t submit_ns = 0;
  };

  struct TimingWindow {
    std::uint64_t window_start_ns = 0;
    std::uint64_t wait_timeouts = 0;
    std::vector<std::uint64_t> submit_to_scanout_ns;
    std::vector<std::uint64_t> acquire_to_scanout_ns;
    std::vector<std::uint64_t> submit_to_queue_end_ns;
    std::vector<std::uint64_t> wait_durations_ns;
  };

  struct DeviceState {
    VkDevice device = VK_NULL_HANDLE;
    VkPhysicalDevice physical_device = VK_NULL_HANDLE;
    bool present_id1 = false;
    bool present_wait1 = false;
    bool present_id2 = false;
    bool present_wait2 = false;
    bool present_timing = false;
    bool anti_lag = false;
    bool nv_low_latency2 = false;
    bool fifo_latest_ready = false;

    PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR get_surface_capabilities2 =
        nullptr;
#ifdef VK_KHR_present_wait
    PFN_vkWaitForPresentKHR wait_for_present = nullptr;
#endif
#ifdef VK_KHR_present_wait2
    PFN_vkWaitForPresent2KHR wait_for_present2 = nullptr;
#endif
#ifdef VK_AMD_anti_lag
    PFN_vkAntiLagUpdateAMD anti_lag_update = nullptr;
#endif
#ifdef VK_NV_low_latency2
    PFN_vkSetLatencySleepModeNV set_latency_sleep_mode_nv = nullptr;
    PFN_vkLatencySleepNV latency_sleep_nv = nullptr;
    PFN_vkSetLatencyMarkerNV set_latency_marker_nv = nullptr;
    PFN_vkCreateSemaphore create_semaphore = nullptr;
    PFN_vkDestroySemaphore destroy_semaphore = nullptr;
    PFN_vkWaitSemaphores wait_semaphores = nullptr;
#endif
#ifdef VK_EXT_present_timing
    PFN_vkSetSwapchainPresentTimingQueueSizeEXT set_timing_queue_size =
        nullptr;
    PFN_vkGetSwapchainTimingPropertiesEXT get_timing_properties = nullptr;
    PFN_vkGetSwapchainTimeDomainPropertiesEXT get_time_domain_properties =
        nullptr;
    PFN_vkGetPastPresentationTimingEXT get_past_presentation_timing = nullptr;
    PFN_vkGetCalibratedTimestampsKHR get_calibrated_timestamps = nullptr;
#endif
  };

  struct SwapchainState {
    VkDevice device = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    SwapchainPacingSetup setup{};
    std::uint64_t next_present_id = 1;
    std::uint64_t last_presented_id = 0;
    std::uint64_t last_waited_id = 0;
    std::uint64_t pending_acquire_ns = 0;
    std::uint64_t wait_timeouts_total = 0;
    bool host_clock_correlated = true;
    bool use_monotonic_raw = false;
    bool scanout_calibrated = false;
    std::int64_t scanout_to_monotonic_offset_ns = 0;
    bool queue_end_calibrated = false;
    std::int64_t queue_end_to_monotonic_offset_ns = 0;
    std::uint64_t timing_domain_id = 0;
    std::uint64_t nv_sleep_value = 0;
    VkSemaphore nv_timeline_semaphore = VK_NULL_HANDLE;
    PresentRecord ring[kInFlightRingSize]{};
    TimingWindow window{};
    TimingWindow cumulative{};
  };

  DeviceState* FindDeviceLocked(VkDevice device);
  const DeviceState* FindDeviceLocked(VkDevice device) const;
  SwapchainState* FindSwapchainLocked(VkDevice device,
                                      VkSwapchainKHR swapchain);
  const SwapchainState* FindSwapchainLocked(VkDevice device,
                                            VkSwapchainKHR swapchain) const;
  void DestroySwapchainResourcesLocked(const DeviceState* dev,
                                       SwapchainState* sc);
  void EmitTimingWindowLocked(SwapchainState* sc, bool force);

  PresentPacingConfig config_;
  mutable std::mutex mutex_;
  std::vector<DeviceState> devices_;
  std::vector<SwapchainState> swapchains_;
};

}  // namespace mocktail::graphics

#endif  // MOCKTAIL_GRAPHICS_VULKAN_PRESENT_PACING_H_
