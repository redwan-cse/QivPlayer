// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "gfx/angle_backend.hpp"
#include "gfx/render_thread.hpp"

#include <d3d11_4.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace qiv::gfx {

namespace {

template <typename Fn>
bool load_sym(HMODULE mod, const char* name, Fn& out) noexcept {
    FARPROC sym = GetProcAddress(mod, name);
    if (sym == nullptr) {
        return false;
    }
    const auto raw = reinterpret_cast<uintptr_t>(sym);
    out = reinterpret_cast<Fn>(raw);
    return true;
}

template <typename Fn>
bool load_egl_ext(void* (*get_proc)(const char*), const char* name, Fn& out) noexcept {
    if (get_proc == nullptr) {
        return false;
    }
    void* sym = get_proc(name);
    if (sym == nullptr) {
        return false;
    }
    out = reinterpret_cast<Fn>(sym);
    return true;
}

std::filesystem::path executable_dir() {
    wchar_t buf[MAX_PATH]{};
    const DWORD len = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        return {};
    }
    return std::filesystem::path(buf).parent_path();
}

void append_validated_dir(
    std::vector<std::filesystem::path>& dirs,
    const std::filesystem::path& candidate) {
    if (candidate.empty()) {
        return;
    }
    std::error_code ec;
    const auto canon = std::filesystem::weakly_canonical(candidate, ec);
    if (ec || !canon.is_absolute() || !std::filesystem::is_directory(canon, ec) || ec) {
        return;
    }
    dirs.push_back(canon);
}

std::vector<std::filesystem::path> build_angle_search_dirs(const std::filesystem::path& override_dir) {
    std::vector<std::filesystem::path> dirs;
    if (!override_dir.empty()) {
        append_validated_dir(dirs, override_dir);
        return dirs;
    }
    if (const auto exe_dir = executable_dir(); !exe_dir.empty()) {
        append_validated_dir(dirs, exe_dir);
    }
    wchar_t env_buf[1024]{};
    const DWORD env_len = GetEnvironmentVariableW(L"QIV_ANGLE_DIR", env_buf, 1024);
    if (env_len > 0 && env_len < 1024) {
        append_validated_dir(dirs, std::filesystem::path(env_buf));
    }
    append_validated_dir(dirs, std::filesystem::path(L"J:\\DevDrive\\qiv-deps\\stage\\angle\\bin"));
    return dirs;
}

std::string format_egl_err(const char* step, QivEglInt err) {
    char buf[160];
    std::snprintf(buf, sizeof(buf), "%s failed (EGL error 0x%04X)", step, static_cast<unsigned>(err));
    return std::string(buf);
}

} // namespace

bool AngleProcs::load(HMODULE egl_mod, HMODULE gles_mod) noexcept {
    if (egl_mod == nullptr || gles_mod == nullptr) {
        return false;
    }
    bool ok = true;
    ok &= load_sym(egl_mod, "eglGetError", eglGetError);
    ok &= load_sym(egl_mod, "eglGetProcAddress", eglGetProcAddress);
    ok &= load_sym(egl_mod, "eglBindAPI", eglBindAPI);
    ok &= load_sym(egl_mod, "eglInitialize", eglInitialize);
    ok &= load_sym(egl_mod, "eglTerminate", eglTerminate);
    ok &= load_sym(egl_mod, "eglChooseConfig", eglChooseConfig);
    ok &= load_sym(egl_mod, "eglGetConfigAttrib", eglGetConfigAttrib);
    ok &= load_sym(egl_mod, "eglCreateContext", eglCreateContext);
    ok &= load_sym(egl_mod, "eglDestroyContext", eglDestroyContext);
    ok &= load_sym(egl_mod, "eglCreatePbufferSurface", eglCreatePbufferSurface);
    ok &= load_sym(egl_mod, "eglCreatePbufferFromClientBuffer", eglCreatePbufferFromClientBuffer);
    ok &= load_sym(egl_mod, "eglDestroySurface", eglDestroySurface);
    ok &= load_sym(egl_mod, "eglMakeCurrent", eglMakeCurrent);
    ok &= load_sym(egl_mod, "eglReleaseThread", eglReleaseThread);
    if (!ok) {
        return false;
    }

    ok &= load_egl_ext(eglGetProcAddress, "eglCreateDeviceANGLE", eglCreateDeviceANGLE);
    ok &= load_egl_ext(eglGetProcAddress, "eglReleaseDeviceANGLE", eglReleaseDeviceANGLE);
    ok &= load_egl_ext(eglGetProcAddress, "eglGetPlatformDisplayEXT", eglGetPlatformDisplayEXT);

    ok &= load_sym(gles_mod, "glGetString", glGetString);
    ok &= load_sym(gles_mod, "glGetError", glGetError);
    ok &= load_sym(gles_mod, "glViewport", glViewport);
    ok &= load_sym(gles_mod, "glClearColor", glClearColor);
    ok &= load_sym(gles_mod, "glClear", glClear);
    ok &= load_sym(gles_mod, "glEnable", glEnable);
    ok &= load_sym(gles_mod, "glDisable", glDisable);
    ok &= load_sym(gles_mod, "glFlush", glFlush);
    ok &= load_sym(gles_mod, "glFinish", glFinish);
    ok &= load_sym(gles_mod, "glCreateShader", glCreateShader);
    ok &= load_sym(gles_mod, "glShaderSource", glShaderSource);
    ok &= load_sym(gles_mod, "glCompileShader", glCompileShader);
    ok &= load_sym(gles_mod, "glGetShaderiv", glGetShaderiv);
    ok &= load_sym(gles_mod, "glGetShaderInfoLog", glGetShaderInfoLog);
    ok &= load_sym(gles_mod, "glDeleteShader", glDeleteShader);
    ok &= load_sym(gles_mod, "glCreateProgram", glCreateProgram);
    ok &= load_sym(gles_mod, "glAttachShader", glAttachShader);
    ok &= load_sym(gles_mod, "glLinkProgram", glLinkProgram);
    ok &= load_sym(gles_mod, "glGetProgramiv", glGetProgramiv);
    ok &= load_sym(gles_mod, "glGetProgramInfoLog", glGetProgramInfoLog);
    ok &= load_sym(gles_mod, "glUseProgram", glUseProgram);
    ok &= load_sym(gles_mod, "glDeleteProgram", glDeleteProgram);
    ok &= load_sym(gles_mod, "glGetUniformLocation", glGetUniformLocation);
    ok &= load_sym(gles_mod, "glGetAttribLocation", glGetAttribLocation);
    ok &= load_sym(gles_mod, "glUniform1f", glUniform1f);
    ok &= load_sym(gles_mod, "glUniform1i", glUniform1i);
    ok &= load_sym(gles_mod, "glUniform2f", glUniform2f);
    ok &= load_sym(gles_mod, "glUniform3f", glUniform3f);
    ok &= load_sym(gles_mod, "glUniform4f", glUniform4f);
    ok &= load_sym(gles_mod, "glUniformMatrix4fv", glUniformMatrix4fv);
    ok &= load_sym(gles_mod, "glGenBuffers", glGenBuffers);
    ok &= load_sym(gles_mod, "glDeleteBuffers", glDeleteBuffers);
    ok &= load_sym(gles_mod, "glBindBuffer", glBindBuffer);
    ok &= load_sym(gles_mod, "glBufferData", glBufferData);
    ok &= load_sym(gles_mod, "glBufferSubData", glBufferSubData);
    ok &= load_sym(gles_mod, "glGenVertexArrays", glGenVertexArrays);
    ok &= load_sym(gles_mod, "glDeleteVertexArrays", glDeleteVertexArrays);
    ok &= load_sym(gles_mod, "glBindVertexArray", glBindVertexArray);
    ok &= load_sym(gles_mod, "glEnableVertexAttribArray", glEnableVertexAttribArray);
    ok &= load_sym(gles_mod, "glDisableVertexAttribArray", glDisableVertexAttribArray);
    ok &= load_sym(gles_mod, "glVertexAttribPointer", glVertexAttribPointer);
    ok &= load_sym(gles_mod, "glDrawArrays", glDrawArrays);
    ok &= load_sym(gles_mod, "glDrawElements", glDrawElements);
    return ok;
}

void FramePresenter::publish(PublishedFrame frame) noexcept {
    {
        std::lock_guard lock(mutex_);
        latest_ = std::move(frame);
    }
    frame_count_.fetch_add(1u, std::memory_order_release);
}

PublishedFrame FramePresenter::latest() const noexcept {
    std::lock_guard lock(mutex_);
    return latest_;
}

AngleBackend::~AngleBackend() {
    {
        std::lock_guard lock(obj_mutex_);
        if (display_ != nullptr && procs_.eglMakeCurrent != nullptr) {
            (void)procs_.eglMakeCurrent(display_, nullptr, nullptr, nullptr);
        }
        for (auto& [id, ctx] : contexts_) {
            if (ctx != nullptr && procs_.eglDestroyContext != nullptr) {
                (void)procs_.eglDestroyContext(display_, ctx);
            }
        }
        contexts_.clear();
        for (auto& [id, surf] : window_surfaces_) {
            release_surface_slots_locked(surf);
        }
        window_surfaces_.clear();
        color_buffers_.clear();
    }

    if (display_ != nullptr && procs_.eglTerminate != nullptr) {
        (void)procs_.eglTerminate(display_);
        display_ = nullptr;
    }
    if (egl_device_ != nullptr && procs_.eglReleaseDeviceANGLE != nullptr) {
        (void)procs_.eglReleaseDeviceANGLE(egl_device_);
        egl_device_ = nullptr;
    }
    if (procs_.eglReleaseThread != nullptr) {
        (void)procs_.eglReleaseThread();
    }
    if (gles_module_ != nullptr) {
        FreeLibrary(gles_module_);
        gles_module_ = nullptr;
    }
    if (egl_module_ != nullptr) {
        FreeLibrary(egl_module_);
        egl_module_ = nullptr;
    }
}

std::expected<std::unique_ptr<AngleBackend>, std::string> AngleBackend::create(
    ID3D11Device* d3d11_device,
    FramePresenter* presenter,
    const std::filesystem::path& angle_dir_override) {
    if (d3d11_device == nullptr) {
        return std::unexpected("AngleBackend::create: null ID3D11Device");
    }

    auto backend = std::unique_ptr<AngleBackend>(new AngleBackend());
    backend->presenter_ = presenter;

    if (FAILED(d3d11_device->QueryInterface(IID_PPV_ARGS(&backend->ui_device_)))) {
        return std::unexpected("AngleBackend::create: UI device does not support ID3D11Device1");
    }

    // 1. Dynamically locate and load libEGL.dll + libGLESv2.dll.
    const auto search_dirs = build_angle_search_dirs(angle_dir_override);
    std::filesystem::path loaded_dir;
    for (const auto& dir : search_dirs) {
        const auto egl_path = dir / L"libEGL.dll";
        const auto gles_path = dir / L"libGLESv2.dll";
        std::error_code ec;
        if (!std::filesystem::is_regular_file(egl_path, ec) || ec ||
            !std::filesystem::is_regular_file(gles_path, ec) || ec) {
            continue;
        }
        HMODULE gles_mod = LoadLibraryExW(gles_path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (gles_mod == nullptr) {
            continue;
        }
        HMODULE egl_mod = LoadLibraryExW(egl_path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (egl_mod == nullptr) {
            FreeLibrary(gles_mod);
            continue;
        }
        backend->gles_module_ = gles_mod;
        backend->egl_module_ = egl_mod;
        loaded_dir = dir;
        break;
    }

    if (backend->egl_module_ == nullptr || backend->gles_module_ == nullptr) {
        return std::unexpected(
            "AngleBackend::create: unable to load ANGLE libEGL.dll / libGLESv2.dll "
            "(stage standalone ANGLE via .\\tools\\setup_phase3_deps.ps1 or set QIV_ANGLE_DIR)");
    }

    // Create a dedicated ID3D11Device on the EXACT same IDXGIAdapter LUID for ANGLE so
    // ANGLE's StateManager11 never contends with or gets clobbered by D3D11Compositor / ImGui,
    // while sharing VRAM color buffers zero-copy via NT handle + IDXGIKeyedMutex.
    Microsoft::WRL::ComPtr<IDXGIDevice> ui_dxgi;
    Microsoft::WRL::ComPtr<IDXGIAdapter> ui_adapter;
    if (FAILED(d3d11_device->QueryInterface(IID_PPV_ARGS(&ui_dxgi))) ||
        FAILED(ui_dxgi->GetAdapter(&ui_adapter))) {
        return std::unexpected("AngleBackend::create: failed querying IDXGIAdapter from UI device");
    }

    const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
    };
    D3D_FEATURE_LEVEL obtained_level = D3D_FEATURE_LEVEL_11_0;
    const HRESULT dev_hr = D3D11CreateDevice(
        ui_adapter.Get(),
        D3D_DRIVER_TYPE_UNKNOWN,
        nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        levels,
        static_cast<UINT>(std::size(levels)),
        D3D11_SDK_VERSION,
        &backend->angle_device_,
        &obtained_level,
        &backend->angle_context_);
    if (FAILED(dev_hr)) {
        char buf[128];
        std::snprintf(buf, sizeof(buf), "AngleBackend::create: D3D11CreateDevice(ANGLE) failed (0x%08X)",
                      static_cast<unsigned>(dev_hr));
        return std::unexpected(std::string(buf));
    }

    Microsoft::WRL::ComPtr<ID3D11Multithread> multithread;
    if (SUCCEEDED(backend->angle_device_.As(&multithread))) {
        multithread->SetMultithreadProtected(TRUE);
    }

    if (!backend->procs_.load(backend->egl_module_, backend->gles_module_)) {
        return std::unexpected(
            "AngleBackend::create: failed resolving required EGL/ANGLE/GLESv2 symbols from " +
            loaded_dir.string());
    }

    // 2. Bind ANGLE directly to its same-LUID ID3D11Device.
    backend->egl_device_ = backend->procs_.eglCreateDeviceANGLE(
        kEglD3D11DeviceAngle,
        static_cast<void*>(backend->angle_device_.Get()),
        nullptr);
    if (backend->egl_device_ == nullptr) {
        return std::unexpected(
            format_egl_err("eglCreateDeviceANGLE(EGL_D3D11_DEVICE_ANGLE)", backend->procs_.eglGetError()));
    }

    backend->display_ = backend->procs_.eglGetPlatformDisplayEXT(
        kEglPlatformDeviceExt,
        backend->egl_device_,
        nullptr);
    if (backend->display_ == nullptr) {
        return std::unexpected(
            format_egl_err("eglGetPlatformDisplayEXT(EGL_PLATFORM_DEVICE_EXT)", backend->procs_.eglGetError()));
    }

    if (backend->procs_.eglInitialize(backend->display_, &backend->egl_major_, &backend->egl_minor_) == kEglFalse) {
        return std::unexpected(format_egl_err("eglInitialize", backend->procs_.eglGetError()));
    }
    (void)backend->procs_.eglBindAPI(kEglOpenglEsApi);

    const QivEglInt cfg_attribs[] = {
        kEglSurfaceType, kEglPbufferBit,
        kEglRenderableType, kEglOpenglEs3Bit,
        kEglRedSize, 8,
        kEglGreenSize, 8,
        kEglBlueSize, 8,
        kEglAlphaSize, 8,
        kEglDepthSize, 24,
        kEglNone,
    };
    QivEglInt num_configs = 0;
    if (backend->procs_.eglChooseConfig(
            backend->display_, cfg_attribs, &backend->default_config_, 1, &num_configs) == kEglFalse ||
        num_configs < 1 || backend->default_config_ == nullptr) {
        return std::unexpected(format_egl_err("eglChooseConfig(ES3 RGBA8)", backend->procs_.eglGetError()));
    }

    // 3. Probe GL_RENDERER / GL_VERSION on a short-lived context, then release current thread.
    const QivEglInt ctx_attribs[] = {kEglContextClientVersion, 3, kEglNone};
    QivEglContext probe_ctx = backend->procs_.eglCreateContext(
        backend->display_, backend->default_config_, nullptr, ctx_attribs);
    if (probe_ctx != nullptr) {
        const QivEglInt pb_attribs[] = {0x3057, 1, 0x3056, 1, kEglNone}; // EGL_WIDTH=1, EGL_HEIGHT=1
        QivEglSurface probe_surf = backend->procs_.eglCreatePbufferSurface(
            backend->display_, backend->default_config_, pb_attribs);
        if (probe_surf != nullptr &&
            backend->procs_.eglMakeCurrent(backend->display_, probe_surf, probe_surf, probe_ctx) == kEglTrue) {
            if (const auto* r = backend->procs_.glGetString(kGlRenderer)) {
                backend->gl_renderer_ = reinterpret_cast<const char*>(r);
            }
            if (const auto* v = backend->procs_.glGetString(kGlVersion)) {
                backend->gl_version_ = reinterpret_cast<const char*>(v);
            }
            (void)backend->procs_.eglMakeCurrent(backend->display_, nullptr, nullptr, nullptr);
        }
        if (probe_surf != nullptr) {
            (void)backend->procs_.eglDestroySurface(backend->display_, probe_surf);
        }
        (void)backend->procs_.eglDestroyContext(backend->display_, probe_ctx);
    }
    if (backend->procs_.eglReleaseThread != nullptr) {
        (void)backend->procs_.eglReleaseThread();
    }

    return backend;
}

qiv::devices::RenderSessionFactory AngleBackend::create_session_factory() {
    return [this](uint32_t) -> std::unique_ptr<qiv::devices::IAsgContextHandler> {
        return std::make_unique<AngleRenderSession>(*this);
    };
}

int32_t AngleBackend::egl_initialize(int32_t* major, int32_t* minor) const noexcept {
    if (major != nullptr) {
        *major = egl_major_;
    }
    if (minor != nullptr) {
        *minor = egl_minor_;
    }
    return 1;
}

int32_t AngleBackend::egl_choose_config(uint32_t* configs, uint32_t max_configs) const noexcept {
    if (default_config_ == nullptr) {
        return 0;
    }
    if (configs != nullptr && max_configs > 0u) {
        configs[0] = 1u;
    }
    return 1;
}

int32_t AngleBackend::egl_get_config_attrib(uint32_t config_id, int32_t attrib, int32_t* value) const noexcept {
    if (config_id != 1u || default_config_ == nullptr || value == nullptr) {
        return 0;
    }
    QivEglInt val = 0;
    if (procs_.eglGetConfigAttrib(display_, default_config_, attrib, &val) == kEglFalse) {
        return 0;
    }
    *value = val;
    return 1;
}

bool AngleBackend::allocate_surface_slots_locked(
    WindowSurfaceObj& surf,
    uint32_t width,
    uint32_t height) {
    if (width == 0 || height == 0 || width > 8192u || height > 8192u) {
        return false;
    }

    release_surface_slots_locked(surf);

    D3D11_TEXTURE2D_DESC td{};
    td.Width = width;
    td.Height = height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc = {1, 0};
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;

    const QivEglInt pbuffer_attribs[] = {kEglNone};

    for (size_t i = 0; i < kSwapSlotCount; ++i) {
        BufferSlot slot{};
        if (FAILED(angle_device_->CreateTexture2D(&td, nullptr, &slot.angle_texture))) {
            release_surface_slots_locked(surf);
            return false;
        }
        if (FAILED(slot.angle_texture.As(&slot.angle_mutex))) {
            release_surface_slots_locked(surf);
            return false;
        }

        Microsoft::WRL::ComPtr<IDXGIResource1> dxgi_res;
        if (FAILED(slot.angle_texture.As(&dxgi_res))) {
            release_surface_slots_locked(surf);
            return false;
        }
        HANDLE nt_handle = nullptr;
        if (FAILED(dxgi_res->CreateSharedHandle(
                nullptr,
                DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                nullptr,
                &nt_handle)) ||
            nt_handle == nullptr) {
            release_surface_slots_locked(surf);
            return false;
        }

        const HRESULT open_hr = ui_device_->OpenSharedResource1(
            nt_handle, IID_PPV_ARGS(&slot.ui_texture));
        CloseHandle(nt_handle);
        if (FAILED(open_hr)) {
            release_surface_slots_locked(surf);
            return false;
        }
        if (FAILED(slot.ui_texture.As(&slot.ui_mutex))) {
            release_surface_slots_locked(surf);
            return false;
        }
        if (FAILED(ui_device_->CreateShaderResourceView(slot.ui_texture.Get(), nullptr, &slot.ui_srv))) {
            release_surface_slots_locked(surf);
            return false;
        }

        slot.egl_surface = procs_.eglCreatePbufferFromClientBuffer(
            display_,
            kEglD3DTextureAngle,
            static_cast<QivEglClientBuffer>(slot.angle_texture.Get()),
            default_config_,
            pbuffer_attribs);
        if (slot.egl_surface == nullptr) {
            release_surface_slots_locked(surf);
            return false;
        }
        surf.slots[i] = std::move(slot);
    }

    surf.width = width;
    surf.height = height;
    surf.write_idx = 0u;
    return true;
}

void AngleBackend::release_surface_slots_locked(WindowSurfaceObj& surf) noexcept {
    for (auto& slot : surf.slots) {
        if (slot.egl_surface != nullptr && procs_.eglDestroySurface != nullptr) {
            (void)procs_.eglDestroySurface(display_, slot.egl_surface);
            slot.egl_surface = nullptr;
        }
        if (slot.angle_acquired && slot.angle_mutex) {
            if (angle_context_) {
                angle_context_->Flush();
            }
            (void)slot.angle_mutex->ReleaseSync(0);
            slot.angle_acquired = false;
        }
        slot.ui_srv.Reset();
        slot.ui_mutex.Reset();
        slot.ui_texture.Reset();
        slot.angle_mutex.Reset();
        slot.angle_texture.Reset();
    }
    surf.width = 0;
    surf.height = 0;
    surf.write_idx = 0;
}

uint32_t AngleBackend::alloc_handle_locked() noexcept {
    // Skip 0 on 32-bit wraparound and avoid collisions with live handles.
    for (uint32_t tries = 0; tries < 65536u; ++tries) {
        uint32_t h = next_handle_++;
        if (h == 0u) {
            h = next_handle_++;
        }
        if (!color_buffers_.contains(h) && !window_surfaces_.contains(h) && !contexts_.contains(h)) {
            return h;
        }
    }
    return 0u;
}

uint32_t AngleBackend::create_color_buffer(uint32_t width, uint32_t height, uint32_t internal_format) {
    if (width == 0 || height == 0 || width > 8192u || height > 8192u) {
        return 0u;
    }
    std::lock_guard lock(obj_mutex_);
    if (color_buffers_.size() >= kMaxColorBuffers) {
        return 0u;
    }
    const uint32_t handle = alloc_handle_locked();
    if (handle == 0u) {
        return 0u;
    }
    color_buffers_.emplace(handle, ColorBufferObj{width, height, internal_format});
    return handle;
}

void AngleBackend::destroy_color_buffer(uint32_t color_buffer) {
    std::lock_guard lock(obj_mutex_);
    color_buffers_.erase(color_buffer);
}

uint32_t AngleBackend::create_window_surface(uint32_t config_id, uint32_t width, uint32_t height) {
    if (config_id == 0u || width == 0u || height == 0u || width > 8192u || height > 8192u) {
        return 0u;
    }
    std::lock_guard lock(obj_mutex_);
    if (window_surfaces_.size() >= kMaxWindowSurfaces) {
        return 0u;
    }
    WindowSurfaceObj surf{};
    if (!allocate_surface_slots_locked(surf, width, height)) {
        return 0u;
    }
    const uint32_t handle = alloc_handle_locked();
    if (handle == 0u) {
        release_surface_slots_locked(surf);
        return 0u;
    }
    window_surfaces_.emplace(handle, std::move(surf));
    return handle;
}

void AngleBackend::destroy_window_surface(uint32_t surface_id) {
    std::lock_guard lock(obj_mutex_);
    auto it = window_surfaces_.find(surface_id);
    if (it == window_surfaces_.end()) {
        return;
    }
    release_surface_slots_locked(it->second);
    window_surfaces_.erase(it);
}

int32_t AngleBackend::set_window_color_buffer(
    uint32_t surface_id,
    uint32_t color_buffer,
    uint32_t bound_ctx,
    uint32_t bound_draw_surf,
    uint32_t bound_read_surf) {
    const bool is_bound = (bound_ctx != 0u) &&
                          (bound_draw_surf == surface_id || bound_read_surf == surface_id);

    uint32_t target_w = 0u;
    uint32_t target_h = 0u;
    bool need_realloc = false;
    {
        std::lock_guard lock(obj_mutex_);
        auto sit = window_surfaces_.find(surface_id);
        auto cbit = color_buffers_.find(color_buffer);
        if (sit == window_surfaces_.end() || cbit == color_buffers_.end()) {
            return -1;
        }
        sit->second.attached_cb = color_buffer;
        target_w = cbit->second.width;
        target_h = cbit->second.height;
        need_realloc = (sit->second.width != target_w || sit->second.height != target_h);
    }

    if (!need_realloc) {
        return 0;
    }

    // Allocate replacement triple-buffered slots first so allocation failure leaves existing
    // surface completely intact.
    WindowSurfaceObj replacement{};
    {
        std::lock_guard lock(obj_mutex_);
        if (!allocate_surface_slots_locked(replacement, target_w, target_h)) {
            return -1;
        }
    }

    // If this surface is currently bound on this RenderThread, unbind cleanly before destroying
    // its old EGLSurface / D3D11 textures, then re-bind onto the resized surface.
    if (is_bound) {
        uint32_t tmp_ctx = bound_ctx;
        uint32_t tmp_draw = bound_draw_surf;
        uint32_t tmp_read = bound_read_surf;
        (void)make_current(0u, 0u, 0u, tmp_ctx, tmp_draw, &tmp_read);
    }

    {
        std::lock_guard lock(obj_mutex_);
        auto sit = window_surfaces_.find(surface_id);
        if (sit == window_surfaces_.end()) {
            release_surface_slots_locked(replacement);
            return -1;
        }
        replacement.attached_cb = color_buffer;
        WindowSurfaceObj old_surf = std::move(sit->second);
        sit->second = std::move(replacement);
        release_surface_slots_locked(old_surf);
    }

    if (is_bound) {
        uint32_t rebind_ctx = 0u;
        uint32_t rebind_draw = 0u;
        uint32_t rebind_read = 0u;
        return make_current(
            bound_ctx,
            bound_draw_surf,
            bound_read_surf != 0u ? bound_read_surf : bound_draw_surf,
            rebind_ctx,
            rebind_draw,
            &rebind_read);
    }
    return 0;
}

uint32_t AngleBackend::create_context(uint32_t config_id, uint32_t share_ctx_id, uint32_t gl_version) {
    if (config_id == 0u) {
        return 0u;
    }
    std::lock_guard lock(obj_mutex_);
    if (contexts_.size() >= kMaxContexts) {
        return 0u;
    }
    QivEglContext share_ctx = nullptr;
    if (share_ctx_id != 0u) {
        auto it = contexts_.find(share_ctx_id);
        if (it == contexts_.end()) {
            return 0u;
        }
        share_ctx = it->second;
    }
    const QivEglInt major = (gl_version >= 3u) ? 3 : 2;
    const QivEglInt attribs[] = {kEglContextClientVersion, major, kEglNone};
    QivEglContext ctx = procs_.eglCreateContext(display_, default_config_, share_ctx, attribs);
    if (ctx == nullptr) {
        return 0u;
    }
    const uint32_t handle = alloc_handle_locked();
    if (handle == 0u) {
        (void)procs_.eglDestroyContext(display_, ctx);
        return 0u;
    }
    contexts_.emplace(handle, ctx);
    return handle;
}

void AngleBackend::destroy_context(uint32_t context_id) {
    std::lock_guard lock(obj_mutex_);
    auto it = contexts_.find(context_id);
    if (it == contexts_.end()) {
        return;
    }
    if (it->second != nullptr) {
        (void)procs_.eglDestroyContext(display_, it->second);
    }
    contexts_.erase(it);
}

int32_t AngleBackend::make_current(
    uint32_t context_id,
    uint32_t draw_surface_id,
    uint32_t read_surface_id,
    uint32_t& out_bound_ctx,
    uint32_t& out_bound_surf,
    uint32_t* out_bound_read_surf) {
    auto release_surf_mutex = [this](uint32_t surf_id) {
        if (surf_id == 0u) {
            return;
        }
        Microsoft::WRL::ComPtr<IDXGIKeyedMutex> km;
        {
            std::lock_guard lock(obj_mutex_);
            auto sit = window_surfaces_.find(surf_id);
            if (sit != window_surfaces_.end()) {
                auto& slot = sit->second.slots[sit->second.write_idx];
                if (slot.angle_acquired && slot.angle_mutex) {
                    km = slot.angle_mutex;
                    slot.angle_acquired = false;
                }
            }
        }
        if (km) {
            angle_context_->Flush();
            (void)km->ReleaseSync(0);
        }
    };

    const uint32_t prev_draw_surf = out_bound_surf;
    const uint32_t prev_read_surf = (out_bound_read_surf != nullptr) ? *out_bound_read_surf : 0u;

    if (context_id == 0u && draw_surface_id == 0u && read_surface_id == 0u) {
        (void)procs_.eglMakeCurrent(display_, nullptr, nullptr, nullptr);
        release_surf_mutex(prev_draw_surf);
        if (prev_read_surf != 0u && prev_read_surf != prev_draw_surf) {
            release_surf_mutex(prev_read_surf);
        }
        out_bound_ctx = 0u;
        out_bound_surf = 0u;
        if (out_bound_read_surf != nullptr) {
            *out_bound_read_surf = 0u;
        }
        return 0;
    }

    if (read_surface_id != draw_surface_id && out_bound_read_surf == nullptr) {
        return -1;
    }

    QivEglContext egl_ctx = nullptr;
    QivEglSurface egl_draw = nullptr;
    QivEglSurface egl_read = nullptr;
    Microsoft::WRL::ComPtr<IDXGIKeyedMutex> draw_mutex;
    Microsoft::WRL::ComPtr<IDXGIKeyedMutex> read_mutex;
    bool need_draw_acquire = false;
    bool need_read_acquire = false;
    {
        std::lock_guard lock(obj_mutex_);
        auto cit = contexts_.find(context_id);
        auto dit = window_surfaces_.find(draw_surface_id);
        auto rit = window_surfaces_.find(read_surface_id);
        if (cit == contexts_.end() || dit == window_surfaces_.end() || rit == window_surfaces_.end()) {
            return -1;
        }
        egl_ctx = cit->second;
        auto& dslot = dit->second.slots[dit->second.write_idx];
        auto& rslot = rit->second.slots[rit->second.write_idx];
        egl_draw = dslot.egl_surface;
        egl_read = rslot.egl_surface;
        if (!dslot.angle_acquired && dslot.angle_mutex) {
            draw_mutex = dslot.angle_mutex;
            need_draw_acquire = true;
        }
        if (read_surface_id != draw_surface_id && !rslot.angle_acquired && rslot.angle_mutex) {
            read_mutex = rslot.angle_mutex;
            need_read_acquire = true;
        }
    }

    if (need_draw_acquire && draw_mutex) {
        if (draw_mutex->AcquireSync(0, 1000) != S_OK) {
            return -1;
        }
    }
    if (need_read_acquire && read_mutex) {
        if (read_mutex->AcquireSync(0, 1000) != S_OK) {
            if (need_draw_acquire && draw_mutex) {
                (void)draw_mutex->ReleaseSync(0);
            }
            return -1;
        }
    }

    if (procs_.eglMakeCurrent(display_, egl_draw, egl_read, egl_ctx) == kEglFalse) {
        if (need_read_acquire && read_mutex) {
            (void)read_mutex->ReleaseSync(0);
        }
        if (need_draw_acquire && draw_mutex) {
            (void)draw_mutex->ReleaseSync(0);
        }
        return -1;
    }

    {
        std::lock_guard lock(obj_mutex_);
        if (need_draw_acquire) {
            if (auto dit = window_surfaces_.find(draw_surface_id); dit != window_surfaces_.end()) {
                dit->second.slots[dit->second.write_idx].angle_acquired = true;
            }
        }
        if (need_read_acquire) {
            if (auto rit = window_surfaces_.find(read_surface_id); rit != window_surfaces_.end()) {
                rit->second.slots[rit->second.write_idx].angle_acquired = true;
            }
        }
    }

    // Release previously bound surface mutex(es) if we switched away from them.
    if (prev_draw_surf != 0u && prev_draw_surf != draw_surface_id && prev_draw_surf != read_surface_id) {
        release_surf_mutex(prev_draw_surf);
    }
    if (prev_read_surf != 0u && prev_read_surf != prev_draw_surf &&
        prev_read_surf != draw_surface_id && prev_read_surf != read_surface_id) {
        release_surf_mutex(prev_read_surf);
    }

    out_bound_ctx = context_id;
    out_bound_surf = draw_surface_id;
    if (out_bound_read_surf != nullptr) {
        *out_bound_read_surf = read_surface_id;
    }
    return 0;
}

int32_t AngleBackend::flush_window_color_buffer(
    uint32_t surface_id,
    uint32_t current_context_id) {
    if (current_context_id == 0u) {
        return -1;
    }

    PublishedFrame frame{};
    QivEglContext egl_ctx = nullptr;
    QivEglSurface next_surface = nullptr;
    Microsoft::WRL::ComPtr<IDXGIKeyedMutex> finished_angle_mutex;
    Microsoft::WRL::ComPtr<IDXGIKeyedMutex> next_angle_mutex;
    bool finished_was_acquired = false;
    bool next_needs_acquire = false;
    uint32_t finished_idx = 0u;
    uint32_t next_idx = 0u;

    {
        std::lock_guard lock(obj_mutex_);
        auto sit = window_surfaces_.find(surface_id);
        auto cit = contexts_.find(current_context_id);
        if (sit == window_surfaces_.end() || cit == contexts_.end()) {
            return -1;
        }
        auto& surf = sit->second;
        finished_idx = surf.write_idx;
        next_idx = (finished_idx + 1u) % static_cast<uint32_t>(kSwapSlotCount);

        auto& finished_slot = surf.slots[finished_idx];
        auto& next_slot = surf.slots[next_idx];

        frame.srv = finished_slot.ui_srv;
        frame.texture = finished_slot.ui_texture;
        frame.keyed_mutex = finished_slot.ui_mutex;
        frame.width = surf.width;
        frame.height = surf.height;
        frame.y_inverted = true;

        finished_angle_mutex = finished_slot.angle_mutex;
        finished_was_acquired = finished_slot.angle_acquired;
        next_surface = next_slot.egl_surface;
        next_angle_mutex = next_slot.angle_mutex;
        next_needs_acquire = !next_slot.angle_acquired;
        egl_ctx = cit->second;
    }

    if (egl_ctx == nullptr || next_surface == nullptr) {
        return -1;
    }

    // 1. Flush ANGLE GL commands & acquire the next triple-buffer slot BEFORE mutating state.
    procs_.glFlush();
    if (next_needs_acquire && next_angle_mutex) {
        if (next_angle_mutex->AcquireSync(0, 1000) != S_OK) {
            return -1;
        }
    }

    // 2. Rotate ANGLE onto next_surface so finished_slot is unbound (spec-defined D3D11 texture).
    if (procs_.eglMakeCurrent(display_, next_surface, next_surface, egl_ctx) == kEglFalse) {
        if (next_needs_acquire && next_angle_mutex) {
            (void)next_angle_mutex->ReleaseSync(0);
        }
        return -1;
    }
    angle_context_->Flush();

    // 3. Release finished slot's ANGLE keyed mutex (GPU fence publishes completed writes to UI device).
    if (finished_was_acquired && finished_angle_mutex) {
        (void)finished_angle_mutex->ReleaseSync(0);
    }

    // 4. Commit slot rotation and publish zero-copy frame to FramePresenter.
    {
        std::lock_guard lock(obj_mutex_);
        auto sit = window_surfaces_.find(surface_id);
        if (sit == window_surfaces_.end()) {
            return -1;
        }
        sit->second.slots[finished_idx].angle_acquired = false;
        sit->second.slots[next_idx].angle_acquired = true;
        sit->second.write_idx = next_idx;
    }

    frame.frame_seq = frame_seq_.fetch_add(1u, std::memory_order_acq_rel) + 1u;
    if (presenter_ != nullptr) {
        presenter_->publish(std::move(frame));
    }
    return 0;
}

void AngleBackend::release_thread() noexcept {
    if (display_ != nullptr && procs_.eglMakeCurrent != nullptr) {
        (void)procs_.eglMakeCurrent(display_, nullptr, nullptr, nullptr);
    }
    if (procs_.eglReleaseThread != nullptr) {
        (void)procs_.eglReleaseThread();
    }
}

} // namespace qiv::gfx
