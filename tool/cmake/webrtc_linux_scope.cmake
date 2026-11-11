# Applied only to the hash-verified build-local Linux SDK copy.
# No pub-cache edit and no change to Windows native translation units.
function(nonet_linux_replace variable needle replacement)
  string(FIND "${${variable}}" "${needle}" first)
  if(first LESS 0)
    message(FATAL_ERROR "Review WebRTC Linux scope anchor")
  endif()
  string(LENGTH "${needle}" needle_length)
  math(EXPR after "${first} + ${needle_length}")
  string(SUBSTRING "${${variable}}" ${after} -1 tail)
  string(FIND "${tail}" "${needle}" duplicate)
  if(NOT duplicate LESS 0)
    message(FATAL_ERROR "Review duplicate WebRTC Linux scope anchor")
  endif()
  string(REPLACE "${needle}" "${replacement}" patched "${${variable}}")
  set(${variable} "${patched}" PARENT_SCOPE)
endfunction()

get_filename_component(NONET_LINUX_SCOPE_ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
set(NONET_LINUX_SCOPE_PLUGIN "${NONET_WEBRTC_COPY}/linux/flutter_webrtc_plugin.cc")
file(READ "${NONET_LINUX_SCOPE_PLUGIN}" NONET_LINUX_SCOPE_TEXT)
string(REPLACE "\r\n" "\n" NONET_LINUX_SCOPE_TEXT "${NONET_LINUX_SCOPE_TEXT}")
nonet_linux_replace(NONET_LINUX_SCOPE_TEXT
  [==[#include "task_runner_linux.h"]==]
  [==[#include "webrtc_dispatch.h"
#include "monitor_recording_bridge_linux.h"
#include "monitor_recording_program.h"
#include "monitor_preview_bridge_linux.h"
#include <set>
#include <mutex>
#include <stdexcept>]==])
nonet_linux_replace(NONET_LINUX_SCOPE_TEXT
  [==[static flutter_webrtc_plugin::FlutterWebRTC* g_shared_instance = nullptr;]==]
  [==[// The legacy raw getter is usable only when a single engine is live.
// Selected receivers never resolve through it.
static std::mutex nonet_instances_mutex;
static std::set<flutter_webrtc_plugin::FlutterWebRTC*> nonet_instances;]==])
nonet_linux_replace(NONET_LINUX_SCOPE_TEXT
  [==[  static void RegisterWithRegistrar(PluginRegistrar* registrar) {
    auto channel = std::make_unique<MethodChannel>(
        registrar->messenger(), kChannelName,
        &flutter::StandardMethodCodec::GetInstance());

    auto* channel_pointer = channel.get();

    // Uses new instead of make_unique due to private constructor.
    std::unique_ptr<FlutterWebRTCPluginImpl> plugin(
        new FlutterWebRTCPluginImpl(registrar, std::move(channel)));

    channel_pointer->SetMethodCallHandler(
        [plugin_pointer = plugin.get()](const auto& call, auto result) {
          plugin_pointer->HandleMethodCall(call, std::move(result));
        });

    registrar->AddPlugin(std::move(plugin));
  }

  virtual ~FlutterWebRTCPluginImpl() {}

]==]
  [==[  static void RegisterWithRegistrar(FlPluginRegistrar* host) {
    auto* core = fl_plugin_registrar_get_messenger(host);
    if (g_object_get_data(G_OBJECT(core), "nonet-webrtc-owner")) return;
    auto registrar = std::make_shared<PluginRegistrar>(host);
    auto dispatch = std::make_shared<nonet::LinuxWebRtcDispatch>(core);
    auto channel = std::make_unique<MethodChannel>(
        dispatch.get(), kChannelName, &flutter::StandardMethodCodec::GetInstance());
    auto* channel_pointer = channel.get();
    std::unique_ptr<FlutterWebRTCPluginImpl> plugin(
        new FlutterWebRTCPluginImpl(registrar.get(), std::move(channel), dispatch, core, registrar, fl_plugin_registrar_get_texture_registrar(host)));
    auto* plugin_pointer = plugin.get();
    registrar->AddPlugin(std::move(plugin));
    g_object_set_data(G_OBJECT(core), "nonet-webrtc-owner", plugin_pointer);
    if (!dispatch->BindOwner(registrar, [plugin_pointer] { plugin_pointer->Retire(); })) return;
    channel_pointer->SetMethodCallHandler(
        [plugin_pointer](const auto& call, auto result) {
          plugin_pointer->HandleMethodCall(call, std::move(result));
        });
  }

  virtual ~FlutterWebRTCPluginImpl() { Retire(); }

  void Retire() {
    if (retired_) return;
    if (!retiring_) {
      retiring_ = true;
      dispatch_->Retire();
      // The compatibility getter must stop exposing this engine immediately,
      // even when its private recording worker still needs time to drain.
      std::lock_guard<std::mutex> lock(nonet_instances_mutex);
      nonet_instances.erase(webrtc_.get());
    }
    // A pending native helper retains this registrar through its original
    // source owner. Independent main-context completion retries retirement.
    const bool preview_closed = !nonet_preview_ || nonet_preview_->Retire();
    const bool recording_closed = !nonet_recorder_ || nonet_recorder_->Retire();
    if (!preview_closed || !recording_closed)
      throw std::runtime_error("Native recording drain is pending");
    if (g_object_get_data(G_OBJECT(core_), "nonet-webrtc-owner") == this)
      g_object_set_data(G_OBJECT(core_), "nonet-webrtc-owner", nullptr);
    // SDK callbacks/requests can no longer enter Dart or a replacement engine.
    // Close peers and their factory while this dispatch and textures still live.
    webrtc_.reset();
    if (nonet_recorder_) nonet_recorder_->EngineDrained();
    channel_->SetMethodCallHandler(nullptr);
    retired_ = true;
  }

]==])
nonet_linux_replace(NONET_LINUX_SCOPE_TEXT
  [==[BinaryMessenger* messenger() { return messenger_; }]==]
  [==[BinaryMessenger* messenger() { return dispatch_.get(); }]==])
nonet_linux_replace(NONET_LINUX_SCOPE_TEXT
  [==[TaskRunner* task_runner() { return task_runner_.get(); }]==]
  [==[TaskRunner* task_runner() { return dispatch_.get(); }]==])
nonet_linux_replace(NONET_LINUX_SCOPE_TEXT
  [==[  FlutterWebRTCPluginImpl(PluginRegistrar* registrar,
                          std::unique_ptr<MethodChannel> channel)
      : channel_(std::move(channel)),
        messenger_(registrar->messenger()),
        textures_(registrar->texture_registrar()),
        task_runner_(std::make_unique<TaskRunnerLinux>()) {
    webrtc_ = std::make_unique<FlutterWebRTC>(this);
    g_shared_instance = webrtc_.get();
  }

]==]
  [==[  FlutterWebRTCPluginImpl(PluginRegistrar* registrar,
                          std::unique_ptr<MethodChannel> channel,
                          std::shared_ptr<nonet::LinuxWebRtcDispatch> dispatch,
                          FlBinaryMessenger* core, std::weak_ptr<void> owner, FlTextureRegistrar* native_textures)
      : dispatch_(std::move(dispatch)), channel_(std::move(channel)),
        textures_(registrar->texture_registrar()), core_(core), owner_(std::move(owner)) {
    webrtc_ = std::make_unique<FlutterWebRTC>(this);
    nonet_recorder_ = std::make_unique<nonet::LinuxMonitorRecordingBridge>(core,
      [this](const std::string& id) {
        return libwebrtc::scoped_refptr<libwebrtc::RTCPeerConnection>(
            webrtc_ ? webrtc_->PeerConnectionForId(id) : nullptr);
      }, [this] { return owner_.lock(); }, nonet::LinuxMonitorCodecProgram());
    nonet_recorder_->on_retirement_ready = [weak = std::weak_ptr<nonet::LinuxWebRtcDispatch>(dispatch_)] {
      if (const auto dispatch = weak.lock()) dispatch->Retire();
    };
    nonet_preview_ = std::make_unique<nonet::LinuxMonitorPreviewBridge>(core,
      [this] { return owner_.lock(); }, nonet::LinuxMonitorCodecProgram(), nonet::LinuxMonitorPreviewBridge::Support{}, native_textures);
    nonet_preview_->on_retirement_ready = [weak = std::weak_ptr<nonet::LinuxWebRtcDispatch>(dispatch_)] {
      if (const auto dispatch = weak.lock()) dispatch->Retire();
    };
    std::lock_guard<std::mutex> lock(nonet_instances_mutex);
    nonet_instances.insert(webrtc_.get());
  }

]==])
nonet_linux_replace(NONET_LINUX_SCOPE_TEXT
  [==[    // handle method call and forward to webrtc native sdk.]==]
  [==[    if (nonet_preview_->Handle(method_call, result)) return;
    if (retiring_ || !dispatch_->active() || !webrtc_) {
      result->Error("engine_retired", "Native session is closed");
      return;
    }
    if (nonet_recorder_->Handle(method_call, result)) return;
    // handle method call and forward to webrtc native sdk.]==])
nonet_linux_replace(NONET_LINUX_SCOPE_TEXT
  [==[  std::unique_ptr<MethodChannel> channel_;]==]
  [==[  std::shared_ptr<nonet::LinuxWebRtcDispatch> dispatch_;
  std::unique_ptr<MethodChannel> channel_;]==])
nonet_linux_replace(NONET_LINUX_SCOPE_TEXT
  [==[  BinaryMessenger* messenger_;
]==]
  [==[]==])
nonet_linux_replace(NONET_LINUX_SCOPE_TEXT
  [==[  std::unique_ptr<TaskRunner> task_runner_;]==]
  [==[  FlBinaryMessenger* core_;
  std::weak_ptr<void> owner_;
  std::unique_ptr<nonet::LinuxMonitorRecordingBridge> nonet_recorder_;
  std::unique_ptr<nonet::LinuxMonitorPreviewBridge> nonet_preview_;
  bool retiring_ = false, retired_ = false;]==])
nonet_linux_replace(NONET_LINUX_SCOPE_TEXT
  [==[  static auto* plugin_registrar = new flutter::PluginRegistrar(registrar);
  flutter_webrtc_plugin::FlutterWebRTCPluginImpl::RegisterWithRegistrar(
      plugin_registrar);]==]
  [==[  flutter_webrtc_plugin::FlutterWebRTCPluginImpl::RegisterWithRegistrar(registrar);]==])
nonet_linux_replace(NONET_LINUX_SCOPE_TEXT
  [==[  return g_shared_instance;]==]
  [==[  std::lock_guard<std::mutex> lock(nonet_instances_mutex);
  return nonet_instances.size() == 1 ? *nonet_instances.begin() : nullptr;]==])
file(WRITE "${NONET_LINUX_SCOPE_PLUGIN}" "${NONET_LINUX_SCOPE_TEXT}")

set(NONET_LINUX_SCOPE_BASE "${NONET_WEBRTC_COPY}/common/cpp/src/flutter_webrtc_base.cc")
file(READ "${NONET_LINUX_SCOPE_BASE}" NONET_LINUX_BASE_TEXT)
string(REPLACE "\r\n" "\n" NONET_LINUX_BASE_TEXT "${NONET_LINUX_BASE_TEXT}")
nonet_linux_replace(NONET_LINUX_BASE_TEXT
  [==[#include "flutter_webrtc_base.h"]==]
  [==[#include "flutter_webrtc_base.h"
#include "webrtc_runtime.h"]==])
nonet_linux_replace(NONET_LINUX_BASE_TEXT
  [==[  if (webrtc_initialized_) {
    LibWebRTC::Terminate();
  }]==]
  [==[  if (webrtc_initialized_) {
    if (audio_device_) audio_device_->OnDeviceChange({});
    for (auto& entry : video_capturers_) {
      if (entry.second->CaptureStarted()) entry.second->StopCapture();
    }
    for (auto& entry : peerconnections_) {
      entry.second->Close();
      entry.second->DeRegisterRTCPeerConnectionObserver();
      factory_->Delete(entry.second);
    }
    peerconnections_.clear();
    peerconnection_observers_.clear();
    data_channel_observers_.clear();
    renders_.clear();
    local_streams_.clear();
    local_tracks_.clear();
    video_capturers_.clear();
    key_providers_.clear();
    audio_device_ = nullptr;
    video_device_ = nullptr;
    desktop_device_ = nullptr;
    audio_processing_ = nullptr;
    factory_->Terminate();
    factory_ = nullptr;
    nonet::ReleaseLinuxWebRtcRuntime();
  }]==])
nonet_linux_replace(NONET_LINUX_BASE_TEXT
  [==[  if (field_trials.empty()) {
    LibWebRTC::Initialize();
  } else {
    LibWebRTC::InitializeWithFieldTrials(
        libwebrtc::vector<libwebrtc::string>(field_trials));
  }

  factory_ = LibWebRTC::CreateRTCPeerConnectionFactory();
  factory_->Initialize();
]==]
  [==[  factory_ = nonet::AcquireLinuxWebRtcFactory(
      libwebrtc::vector<libwebrtc::string>(field_trials));
]==])
nonet_linux_replace(NONET_LINUX_BASE_TEXT
  [==[  webrtc_initialized_ = true;
  warp_enabled_]==]
  [==[  warp_enabled_]==])
nonet_linux_replace(NONET_LINUX_BASE_TEXT
  [==[  factory_ = nonet::AcquireLinuxWebRtcFactory(
      libwebrtc::vector<libwebrtc::string>(field_trials));]==]
  [==[  factory_ = nonet::AcquireLinuxWebRtcFactory(
      libwebrtc::vector<libwebrtc::string>(field_trials));
  webrtc_initialized_ = true;]==])
file(WRITE "${NONET_LINUX_SCOPE_BASE}" "${NONET_LINUX_BASE_TEXT}")

set(NONET_LINUX_SCOPE_METHODS "${NONET_WEBRTC_COPY}/common/cpp/src/flutter_webrtc.cc")
file(READ "${NONET_LINUX_SCOPE_METHODS}" NONET_LINUX_METHODS_TEXT)
string(REPLACE "\r\n" "\n" NONET_LINUX_METHODS_TEXT "${NONET_LINUX_METHODS_TEXT}")
nonet_linux_replace(NONET_LINUX_METHODS_TEXT
  [==[#include "flutter_webrtc.h"]==]
  [==[#include "flutter_webrtc.h"
#include "webrtc_runtime.h"]==])
nonet_linux_replace(NONET_LINUX_METHODS_TEXT
  [==[    std::unique_ptr<MethodResultProxy> result) {
  if (method_call.method_name().compare("initialize") == 0) {]==]
  [==[    std::unique_ptr<MethodResultProxy> result) {
  const auto ensure_ready = [&](bool warp = false, bool zero_delay = false) {
    try {
      EnsureWebRTCInitialized(warp, zero_delay);
      return true;
    } catch (const nonet::LinuxWebRtcUnavailable&) {
      result->Error("audio_unavailable", "Local audio is unavailable");
      return false;
    }
  };
  if (method_call.method_name().compare("initialize") == 0) {]==])
nonet_linux_replace(NONET_LINUX_METHODS_TEXT
  [==[    EnsureWebRTCInitialized(findBoolean(options, "enableWARP"),
                            findBoolean(options, "zeroPlayoutDelay"));]==]
  [==[    if (!ensure_ready(findBoolean(options, "enableWARP"),
                      findBoolean(options, "zeroPlayoutDelay"))) return;]==])
nonet_linux_replace(NONET_LINUX_METHODS_TEXT
  [==[  EnsureWebRTCInitialized();]==]
  [==[  if (!ensure_ready()) return;]==])
file(WRITE "${NONET_LINUX_SCOPE_METHODS}" "${NONET_LINUX_METHODS_TEXT}")
set(NONET_LINUX_SCOPE_CMAKE "${NONET_WEBRTC_COPY}/linux/CMakeLists.txt")
file(READ "${NONET_LINUX_SCOPE_CMAKE}" NONET_LINUX_SCOPE_CMAKE_TEXT)
string(REPLACE "\r\n" "\n" NONET_LINUX_SCOPE_CMAKE_TEXT "${NONET_LINUX_SCOPE_CMAKE_TEXT}")
# NoNetChat never captures system/desktop audio. Merely installing the public
# preview headers must not enable upstream's loopback or add an ELF dependency
# on libpulse/simple, which would break text-chat startup on a headless host.
nonet_linux_replace(NONET_LINUX_SCOPE_CMAKE_TEXT
  [==[find_package(PkgConfig)
if(PkgConfig_FOUND)
  pkg_check_modules(PULSE IMPORTED_TARGET libpulse libpulse-simple)
endif()
if(TARGET PkgConfig::PULSE)
  message(STATUS "flutter_webrtc: libpulse found -- enabling Linux system-audio loopback capture.")
  target_compile_definitions(${PLUGIN_NAME} PRIVATE HAVE_LIBPULSE)
  target_link_libraries(${PLUGIN_NAME} PRIVATE PkgConfig::PULSE)
else()
  message(WARNING "flutter_webrtc: libpulse NOT found -- Linux system-audio loopback capture disabled (getDisplayMedia({audio:true}) yields no audio track). Install the libpulse dev package to enable it.")
endif()]==]
  [==[message(STATUS "NoNetChat: system-audio loopback capture disabled; owned preview uses optional public Pulse API.")]==])
string(REGEX MATCHALL "[.][.]/third_party/libwebrtc" NONET_LINUX_SDK_PATHS "${NONET_LINUX_SCOPE_CMAKE_TEXT}")
list(LENGTH NONET_LINUX_SDK_PATHS NONET_LINUX_SDK_PATH_COUNT)
if(NOT NONET_LINUX_SDK_PATH_COUNT EQUAL 4)
  message(FATAL_ERROR "Review Linux WebRTC SDK source paths")
endif()
string(REPLACE "\${CMAKE_CURRENT_SOURCE_DIR}/../third_party/libwebrtc"
  "\${NONET_LINUX_SDK_ROOT}" NONET_LINUX_SCOPE_CMAKE_TEXT "${NONET_LINUX_SCOPE_CMAKE_TEXT}")
file(WRITE "${NONET_LINUX_SCOPE_CMAKE}" "${NONET_LINUX_SCOPE_CMAKE_TEXT}")

set(NONET_LINUX_SCOPE_SOURCES
  "${NONET_LINUX_SCOPE_ROOT}/linux/native/webrtc_dispatch.cc"
  "${NONET_LINUX_SCOPE_ROOT}/linux/native/webrtc_runtime.cc"
  "${NONET_LINUX_SCOPE_ROOT}/linux/native/monitor_recording_bridge_linux.cc"
  "${NONET_LINUX_SCOPE_ROOT}/linux/native/monitor_recording_program.cc"
  "${NONET_LINUX_SCOPE_ROOT}/linux/native/monitor_recording_support.cc"
  "${NONET_LINUX_SCOPE_ROOT}/linux/native/monitor_received_source.cc"
  "${NONET_LINUX_SCOPE_ROOT}/linux/native/monitor_received_media.cc"
  "${NONET_LINUX_SCOPE_ROOT}/linux/native/monitor_preview_output.cc"
  "${NONET_LINUX_SCOPE_ROOT}/linux/native/monitor_preview_texture.cc"
  "${NONET_LINUX_SCOPE_ROOT}/linux/native/monitor_preview_bridge_linux.cc"
  "${NONET_LINUX_SCOPE_ROOT}/linux/native/monitor_codec_process.cc"
  "${NONET_LINUX_SCOPE_ROOT}/linux/native/monitor_recording_ipc.cc")
