#include "monitor_preview_texture.h"
#include <epoxy/gl.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <mutex>
#include <thread>
#include <utility>

namespace nonet {
namespace {
struct Pool;
struct Receipt {
  std::atomic<bool> closed{false};
  std::weak_ptr<Pool> owner;
  std::mutex mutex;
  std::thread::id expected_raster;
};
void Changed(const std::weak_ptr<Pool>& owner) noexcept;
struct Held { GObject* object = nullptr; std::shared_ptr<Receipt> receipt; };
struct Ticket {
  std::array<Held,2> held;
  std::atomic<bool> claimed{false};
  const std::thread::id platform;
  explicit Ticket(std::thread::id thread) : platform(thread) {}
  void Drain() noexcept {
    if (std::this_thread::get_id() == platform || claimed.exchange(true)) return;
    try {
      for (auto& value : held) {
        if (!value.object) continue;
        {
          std::lock_guard<std::mutex> lock(value.receipt->mutex);
          if (value.receipt->expected_raster == std::thread::id())
            value.receipt->expected_raster = std::this_thread::get_id();
        }
        auto* object = std::exchange(value.object,nullptr);
        g_object_unref(object);
      }
    } catch (...) { claimed.store(false); }
  }

  bool Closed() const noexcept {
    if (!claimed.load()) return false;
    for (const auto& value : held) if (value.receipt && !value.receipt->closed.load()) return false;
    return true;
  }
};
struct Pixels {
  std::mutex mutex;
  std::shared_ptr<const MonitorDecodedVideo> frame;
  std::vector<guint8> scratch = std::vector<guint8>(MonitorDecodedVideo::rgba_bytes);
  std::atomic<bool> retired{false};
  bool populated = false;
  std::shared_ptr<Receipt> receipt;
};
typedef struct _NonetPreviewPixels { FlPixelBufferTexture parent; Pixels* data; } NonetPreviewPixels;
typedef struct _NonetPreviewPixelsClass { FlPixelBufferTextureClass parent_class; } NonetPreviewPixelsClass;
G_DEFINE_TYPE(NonetPreviewPixels,nonet_preview_pixels,fl_pixel_buffer_texture_get_type())
struct Blank {
  std::shared_ptr<Ticket> ticket;
  std::shared_ptr<Receipt> receipt;
};
typedef struct _NonetPreviewBlank { FlTextureGL parent; Blank* data; GLuint image; } NonetPreviewBlank;
typedef struct _NonetPreviewBlankClass { FlTextureGLClass parent_class; } NonetPreviewBlankClass;
G_DEFINE_TYPE(NonetPreviewBlank,nonet_preview_blank,fl_texture_gl_get_type())
struct Purpose {
  mutable std::mutex mutex;
  NonetPreviewPixels* pixels = nullptr;
  std::shared_ptr<Receipt> receipt;
  std::shared_ptr<Ticket> ticket;
  std::int64_t texture = -1, sentinel = -1;
  std::uint64_t revision = 0;
  std::atomic<bool> fenced{false}, requested{false}, mark{false}, failed{false}, retry{false}, acknowledged{false};
  bool pixels_unregistered = false, blank_unregistered = false, blank_registered = false, blank_marked = false;
  MonitorPreviewImageRetirement Status() const noexcept {
    try {
      std::lock_guard<std::mutex> held(mutex);
      if (failed.load()) return MonitorPreviewImageRetirement::failed;
      if (acknowledged.load() && ticket && ticket->Closed()) return MonitorPreviewImageRetirement::released;
      return MonitorPreviewImageRetirement::pending;
    } catch (...) { return MonitorPreviewImageRetirement::failed; }
  }
};
struct Pool : std::enable_shared_from_this<Pool> {
  FlTextureRegistrar* registrar;
  const std::thread::id platform = std::this_thread::get_id();
  const MonitorPreviewTextures::Changed changed;
  std::shared_ptr<Purpose> current;
  NonetPreviewBlank* blank = nullptr;
  bool retired = false;
  std::shared_ptr<Pool> emergency_owner;
  explicit Pool(FlTextureRegistrar* value, MonitorPreviewTextures::Changed notify)
      : registrar(FL_TEXTURE_REGISTRAR(g_object_ref(value))), changed(std::move(notify)) {}
  ~Pool() {
    // The final blank contains no user pixels. The engine/registrar keeps its
    // registration through context shutdown; never delete GL on this UI thread.
    if (blank) g_object_unref(blank);
    g_object_unref(registrar);
  }
  bool OnThread() const noexcept { return std::this_thread::get_id() == platform; }
  void Notify() noexcept { try { if (changed) changed(); } catch (...) {} }
  void Dispatch() noexcept {
    if (!OnThread() || !current) return;
    const auto value = current;
    try {
      std::lock_guard<std::mutex> held(value->mutex);
      if (value->retry.exchange(false)) value->failed.store(false);
      if (value->failed.load()) return;
      if (!value->requested.load()) {
        if (value->mark.exchange(false) && value->pixels &&
            !fl_texture_registrar_mark_texture_frame_available(registrar,FL_TEXTURE(value->pixels)))
          value->failed.store(true);
        return;
      }
      if (value->pixels) value->pixels->data->retired.store(true);
      if (!value->pixels_unregistered) {
        if (!value->pixels || !fl_texture_registrar_unregister_texture(registrar,FL_TEXTURE(value->pixels))) {
          value->failed.store(true); return;
        }
        value->pixels_unregistered = true;
      }
      if (!value->blank_unregistered) {
        if (blank && !fl_texture_registrar_unregister_texture(registrar,FL_TEXTURE(blank))) {
          value->failed.store(true); return;
        }
        value->blank_unregistered = true;
      }
      if (!value->ticket) {
        auto ticket = std::make_shared<Ticket>(platform);
        ticket->held[0] = {G_OBJECT(value->pixels),value->receipt};
        if (blank) ticket->held[1] = {G_OBJECT(blank),blank->data->receipt};
        auto* next = reinterpret_cast<NonetPreviewBlank*>(g_object_new(nonet_preview_blank_get_type(),nullptr));
        if (!next) { value->failed.store(true); return; }
        try { next->data = new Blank{ticket,std::make_shared<Receipt>()}; }
        catch (...) { g_object_unref(next); throw; }
        next->data->receipt->owner = weak_from_this();
        value->pixels = nullptr;
        blank = next;
        value->ticket = std::move(ticket);
      }
      if (!value->blank_registered) {
        if (!fl_texture_registrar_register_texture(registrar,FL_TEXTURE(blank))) { value->failed.store(true); return; }
        value->blank_registered = true;
        value->sentinel = fl_texture_get_id(FL_TEXTURE(blank));
      }
      if (!value->blank_marked) {
        if (!fl_texture_registrar_mark_texture_frame_available(registrar,FL_TEXTURE(blank))) { value->failed.store(true); return; }
        value->blank_marked = true;
      }
    } catch (...) { value->failed.store(true); }
  }
};
void Changed(const std::weak_ptr<Pool>& owner) noexcept { if (const auto value = owner.lock()) value->Notify(); }

gboolean Copy(FlPixelBufferTexture* base,const uint8_t** buffer,uint32_t* width,uint32_t* height,GError**) noexcept {
  try {
    auto* data = reinterpret_cast<NonetPreviewPixels*>(base)->data;
    if (!data) return FALSE;
    std::lock_guard<std::mutex> held(data->mutex);
    data->populated = true;
    { std::lock_guard<std::mutex> raster(data->receipt->mutex);
      if (data->receipt->expected_raster == std::thread::id()) data->receipt->expected_raster = std::this_thread::get_id(); }
    if (data->retired.load() || !data->frame) std::fill(data->scratch.begin(),data->scratch.end(),0);
    else std::copy(data->frame->rgba.begin(),data->frame->rgba.end(),data->scratch.begin());
    *buffer = data->scratch.data(); *width = MonitorDecodedVideo::width; *height = MonitorDecodedVideo::height;
    return TRUE;
  } catch (...) { return FALSE; }
}
bool ExpectedRaster(const std::shared_ptr<Receipt>& receipt) noexcept {
  try {
    if (!receipt) return false;
    std::lock_guard<std::mutex> held(receipt->mutex);
    return receipt->expected_raster != std::thread::id() && receipt->expected_raster == std::this_thread::get_id();
  } catch (...) { return false; }
}
void PixelsDispose(GObject* object) noexcept {
  auto* self = reinterpret_cast<NonetPreviewPixels*>(object);
  // FlPixelBufferTexture's dispose deletes GL storage unconditionally. Avoid
  // calling GL without its original raster context. An unexpected retirement
  // remains unproved; its context ultimately owns that GPU allocation.
  if (self->data && ExpectedRaster(self->data->receipt))
    G_OBJECT_CLASS(nonet_preview_pixels_parent_class)->dispose(object);
  else
    G_OBJECT_CLASS(g_type_class_peek_parent(nonet_preview_pixels_parent_class))->dispose(object);
}
void PixelsFinalize(GObject* object) noexcept {
  auto* self = reinterpret_cast<NonetPreviewPixels*>(object);
  const auto receipt = self->data ? self->data->receipt : nullptr;
  const bool native_closed = self->data && (!self->data->populated || ExpectedRaster(receipt));
  delete self->data; self->data = nullptr;
  G_OBJECT_CLASS(nonet_preview_pixels_parent_class)->finalize(object);
  if (receipt) { receipt->closed.store(native_closed); Changed(receipt->owner); }
}
void nonet_preview_pixels_class_init(NonetPreviewPixelsClass* klass) {
  FL_PIXEL_BUFFER_TEXTURE_CLASS(klass)->copy_pixels = Copy;
  G_OBJECT_CLASS(klass)->dispose = PixelsDispose;
  G_OBJECT_CLASS(klass)->finalize = PixelsFinalize;
}
void nonet_preview_pixels_init(NonetPreviewPixels* self) { self->data = nullptr; }

gboolean Populate(FlTextureGL* base,uint32_t* target,uint32_t* name,uint32_t* width,uint32_t* height,GError**) noexcept {
  try {
    auto* self = reinterpret_cast<NonetPreviewBlank*>(base);
    if (!self->data) return FALSE;
    { std::lock_guard<std::mutex> raster(self->data->receipt->mutex);
      if (self->data->receipt->expected_raster == std::thread::id()) self->data->receipt->expected_raster = std::this_thread::get_id(); }
    self->data->ticket->Drain();
    if (!self->image) glGenTextures(1,&self->image);
    if (!self->image) return FALSE;
    glBindTexture(GL_TEXTURE_2D,self->image);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_NEAREST);
    static const uint8_t transparent[4] = {0,0,0,0};
    glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA8,1,1,0,GL_RGBA,GL_UNSIGNED_BYTE,transparent);
    *target = GL_TEXTURE_2D; *name = self->image; *width = *height = 1;
    return TRUE;
  } catch (...) { return FALSE; }
}
void BlankFinalize(GObject* object) noexcept {
  auto* self = reinterpret_cast<NonetPreviewBlank*>(object);
  const auto receipt = self->data ? self->data->receipt : nullptr;
  const bool native_closed = !self->image || (self->data && ExpectedRaster(receipt));
  if (self->image && native_closed) glDeleteTextures(1,&self->image);
  delete self->data; self->data = nullptr;
  G_OBJECT_CLASS(nonet_preview_blank_parent_class)->finalize(object);
  if (receipt) { receipt->closed.store(native_closed); Changed(receipt->owner); }
}
void nonet_preview_blank_class_init(NonetPreviewBlankClass* klass) {
  FL_TEXTURE_GL_CLASS(klass)->populate = Populate;
  G_OBJECT_CLASS(klass)->finalize = BlankFinalize;
}
void nonet_preview_blank_init(NonetPreviewBlank* self) { self->data = nullptr; self->image = 0; }
}  // namespace

struct MonitorPreviewSurface::Impl { std::shared_ptr<Pool> pool; std::shared_ptr<Purpose> purpose; };
struct MonitorPreviewTextures::Impl { std::shared_ptr<Pool> pool; };
MonitorPreviewSurface::MonitorPreviewSurface(std::shared_ptr<Impl> impl) : impl_(std::move(impl)) {}
MonitorPreviewSurface::~MonitorPreviewSurface() { Fence(); }
bool MonitorPreviewSurface::Publish(std::shared_ptr<const MonitorDecodedVideo> frame) noexcept {
  const auto value = impl_->purpose;
  try {
    {
      std::lock_guard<std::mutex> held(value->mutex);
      if (value->fenced.load() || value->failed.load() || !value->pixels ||
          (frame && (frame->rgba.size() != MonitorDecodedVideo::rgba_bytes || !frame->revision || frame->revision < value->revision))) return false;
      std::lock_guard<std::mutex> pixels(value->pixels->data->mutex);
      if (frame) value->revision = frame->revision;
      value->pixels->data->frame = std::move(frame); value->mark.store(true);
    }
    impl_->pool->Notify(); return true;
  } catch (...) { value->failed.store(true); return false; }
}
void MonitorPreviewSurface::Fence() noexcept {
  const auto value = impl_->purpose;
  value->fenced.store(true);
  try { std::lock_guard<std::mutex> held(value->mutex); if (value->pixels) value->pixels->data->retired.store(true); } catch (...) {}
}
MonitorPreviewImageRetirement MonitorPreviewSurface::Retire() noexcept {
  Fence(); const auto value = impl_->purpose;
  if (value->Status() == MonitorPreviewImageRetirement::released) return MonitorPreviewImageRetirement::released;
  if (value->failed.load()) value->retry.store(true);
  value->requested.store(true); impl_->pool->Notify(); return value->Status();
}
std::int64_t MonitorPreviewSurface::Texture() const noexcept { return impl_->purpose->texture; }
std::optional<std::int64_t> MonitorPreviewSurface::DrainTexture() const noexcept {
  const auto value = impl_->purpose;
  try { std::lock_guard<std::mutex> held(value->mutex); if (value->blank_marked && value->sentinel >= 0) return value->sentinel; } catch (...) {}
  return {};
}
bool MonitorPreviewSurface::Confirm(std::int64_t sentinel) noexcept {
  const auto value = impl_->purpose;
  if (!impl_->pool->OnThread()) return false;
  try {
    std::lock_guard<std::mutex> held(value->mutex);
    if (value->failed.load() || !value->requested.load() || !value->blank_marked || value->sentinel != sentinel ||
        !value->ticket || !value->ticket->Closed()) return false;
    value->acknowledged.store(true); return true;
  } catch (...) { return false; }
}
MonitorPreviewImageRetirement MonitorPreviewSurface::Retirement() const noexcept { return impl_->purpose->Status(); }
bool MonitorPreviewSurface::HasFrame() const noexcept {
  const auto value = impl_->purpose;
  try {
    std::lock_guard<std::mutex> held(value->mutex);
    if (value->fenced.load() || value->failed.load() || !value->pixels) return false;
    std::lock_guard<std::mutex> pixels(value->pixels->data->mutex);
    return static_cast<bool>(value->pixels->data->frame);
  } catch (...) { return false; }
}
bool MonitorPreviewSurface::Failed() const noexcept { return impl_->purpose->failed.load(); }
MonitorPreviewTextures::MonitorPreviewTextures(FlTextureRegistrar* registrar,Changed changed) {
  if (FL_IS_TEXTURE_REGISTRAR(registrar)) impl_ = std::make_shared<Impl>(Impl{std::make_shared<Pool>(registrar,std::move(changed))});
}
MonitorPreviewTextures::~MonitorPreviewTextures() {
  if (!Retire() && impl_) impl_->pool->emergency_owner = impl_->pool;
}
bool MonitorPreviewTextures::Available() const noexcept { return impl_ && impl_->pool->OnThread() && !impl_->pool->retired; }
std::shared_ptr<MonitorPreviewSurface> MonitorPreviewTextures::Open() noexcept {
  if (!Available() || !impl_->pool->OnThread()) return {};
  const auto pool = impl_->pool;
  try {
    if (pool->current && pool->current->Status() != MonitorPreviewImageRetirement::released) return {};
    auto value = std::make_shared<Purpose>();
    value->receipt = std::make_shared<Receipt>(); value->receipt->owner = pool;
    // Allocate the returned handle and producer buffers before acquiring a
    // native object or registration. Every later partial acquisition is indexed.
    auto surface = std::shared_ptr<MonitorPreviewSurface>(new MonitorPreviewSurface(
        std::make_shared<MonitorPreviewSurface::Impl>(MonitorPreviewSurface::Impl{pool,value})));
    auto pixels = std::make_unique<Pixels>(); pixels->receipt = value->receipt;
    value->pixels = reinterpret_cast<NonetPreviewPixels*>(g_object_new(nonet_preview_pixels_get_type(),nullptr));
    if (!value->pixels) return {};
    value->pixels->data = pixels.release();
    pool->current = value;
    if (!fl_texture_registrar_register_texture(pool->registrar,FL_TEXTURE(value->pixels))) { value->failed.store(true); return surface; }
    value->texture = fl_texture_get_id(FL_TEXTURE(value->pixels));
    return surface;
  } catch (...) { if (pool->current) pool->current->failed.store(true); return {}; }
}
void MonitorPreviewTextures::Dispatch() noexcept { if (impl_) impl_->pool->Dispatch(); }
bool MonitorPreviewTextures::Retire() noexcept {
  if (!impl_) return true;
  const auto pool = impl_->pool;
  if (!pool->OnThread()) return false;
  pool->retired = true;
  if (!pool->current) return true;
  pool->current->fenced.store(true); pool->current->requested.store(true);
  pool->Dispatch();
  return pool->current->Status() == MonitorPreviewImageRetirement::released;
}
}  // namespace nonet
