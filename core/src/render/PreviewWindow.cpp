#include "cfr/render/PreviewWindow.h"
#include "cfr/common/Logger.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <iomanip>
#include <sstream>

namespace cfr {

namespace {

constexpr wchar_t kPreviewClassName[] = L"CrossFireReborn3DPreviewWndClass";

inline float clampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

inline uint32_t packBgra(float r, float g, float b) {
    uint32_t ri = static_cast<uint32_t>(clampf(r, 0.0f, 1.0f) * 255.0f + 0.5f);
    uint32_t gi = static_cast<uint32_t>(clampf(g, 0.0f, 1.0f) * 255.0f + 0.5f);
    uint32_t bi = static_cast<uint32_t>(clampf(b, 0.0f, 1.0f) * 255.0f + 0.5f);
    return (0xFFu << 24) | (ri << 16) | (gi << 8) | bi;
}

inline void unpackBgra(uint32_t p, float& r, float& g, float& b) {
    r = static_cast<float>((p >> 16) & 0xFFu) * (1.0f / 255.0f);
    g = static_cast<float>((p >> 8) & 0xFFu) * (1.0f / 255.0f);
    b = static_cast<float>(p & 0xFFu) * (1.0f / 255.0f);
}

inline float lumaOf(float r, float g, float b) {
    return 0.299f * r + 0.587f * g + 0.114f * b;
}

std::wstring utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int needed = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), needed);
    return out;
}

struct Vec3 {
    float x, y, z;
    Vec3 operator+(const Vec3& o) const { return {x + o.x, y + o.y, z + o.z}; }
    Vec3 operator-(const Vec3& o) const { return {x - o.x, y - o.y, z - o.z}; }
    Vec3 operator*(float s) const { return {x * s, y * s, z * s}; }
};

inline float dot3(const Vec3& a, const Vec3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline Vec3 norm3(const Vec3& v) {
    float len = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
    return len > 1e-6f ? Vec3{v.x / len, v.y / len, v.z / len} : Vec3{0.0f, 1.0f, 0.0f};
}

// Crisp analytical ray-sphere intersection
inline bool hitSphere(const Vec3& ro, const Vec3& rd, const Vec3& center, float radius, float& tHit, Vec3& nHit) {
    Vec3 oc = ro - center;
    float b = dot3(oc, rd);
    float c = dot3(oc, oc) - radius * radius;
    float disc = b * b - c;
    if (disc < 0.0f) return false;
    float t = -b - std::sqrt(disc);
    if (t <= 0.05f) return false;
    tHit = t;
    Vec3 p = ro + rd * t;
    nHit = norm3(p - center);
    return true;
}

// Crisp analytical ray-AABB intersection (architectural columns & sharp cubes for FSR edge testing)
inline bool hitBox(const Vec3& ro, const Vec3& rd, const Vec3& bmin, const Vec3& bmax, float& tHit, Vec3& nHit) {
    float tmin = -1e9f;
    float tmax = 1e9f;
    int hitAxis = -1;
    float hitSign = 1.0f;

    const float roA[3] = {ro.x, ro.y, ro.z};
    const float rdA[3] = {rd.x, rd.y, rd.z};
    const float mnA[3] = {bmin.x, bmin.y, bmin.z};
    const float mxA[3] = {bmax.x, bmax.y, bmax.z};

    for (int i = 0; i < 3; ++i) {
        if (std::fabs(rdA[i]) < 1e-6f) {
            if (roA[i] < mnA[i] || roA[i] > mxA[i]) return false;
        } else {
            float invD = 1.0f / rdA[i];
            float t1 = (mnA[i] - roA[i]) * invD;
            float t2 = (mxA[i] - roA[i]) * invD;
            float s = -1.0f;
            if (t1 > t2) {
                std::swap(t1, t2);
                s = 1.0f;
            }
            if (t1 > tmin) {
                tmin = t1;
                hitAxis = i;
                hitSign = s;
            }
            tmax = std::min(tmax, t2);
            if (tmin > tmax) return false;
        }
    }
    if (tmin <= 0.05f) return false;
    tHit = tmin;
    nHit = {hitAxis == 0 ? hitSign : 0.0f, hitAxis == 1 ? hitSign : 0.0f, hitAxis == 2 ? hitSign : 0.0f};
    return true;
}

} // namespace

struct PreviewWindowContext {
    PreviewWindow* self = nullptr;
};

static LRESULT CALLBACK PreviewWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* ctx = reinterpret_cast<PreviewWindowContext*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_NCCREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            return TRUE;
        }
        case WM_KEYDOWN: {
            if (wParam == VK_ESCAPE) {
                PostMessageW(hwnd, WM_CLOSE, 0, 0);
                return 0;
            }
            if ((wParam == VK_SPACE || wParam == 'S') && ctx && ctx->self) {
                ctx->self->setSplitCompare(!ctx->self->isSplitCompare());
                return 0;
            }
            break;
        }
        case WM_CLOSE: {
            DestroyWindow(hwnd);
            return 0;
        }
        case WM_DESTROY: {
            PostQuitMessage(0);
            return 0;
        }
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

PreviewWindow::~PreviewWindow() {
    close();
}

bool PreviewWindow::probeVulkanSurfaceSupport() const {
    HMODULE mod = LoadLibraryW(L"vulkan-1.dll");
    if (!mod) return false;
    auto pfnGetInst = reinterpret_cast<void*>(GetProcAddress(mod, "vkGetInstanceProcAddr"));
    FreeLibrary(mod);
    return pfnGetInst != nullptr;
}

void PreviewWindow::setOnClosedCallback(std::function<void()> cb) {
    std::lock_guard<std::mutex> lock(cbMutex_);
    onClosed_ = std::move(cb);
}

bool PreviewWindow::open(uint32_t width, uint32_t height) {
    if (open_.load()) return true;
    close();

    closing_.store(false);
    vulkanSurfaceSupported_.store(probeVulkanSurfaceSupport());
    open_.store(true);

    uiThread_ = std::thread(&PreviewWindow::windowThreadMain, this, width, height);
    Logger::info("PreviewWindow", "Opened 3D Preview Window ({}x{}, VulkanSurfaceProbe={})",
        width, height, vulkanSurfaceSupported_.load());
    return true;
}

void PreviewWindow::close() {
    if (!open_.load() && !uiThread_.joinable()) return;
    closing_.store(true);
    HWND h = static_cast<HWND>(hwnd_);
    if (h && IsWindow(h)) {
        PostMessageW(h, WM_CLOSE, 0, 0);
    }
    if (uiThread_.joinable()) {
        uiThread_.join();
    }
    hwnd_ = nullptr;
    open_.store(false);
    closing_.store(false);
}

void PreviewWindow::windowThreadMain(uint32_t width, uint32_t height) {
    HINSTANCE hInst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = PreviewWndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    wc.lpszClassName = kPreviewClassName;
    RegisterClassExW(&wc);

    RECT rc{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
    AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);

    auto* ctx = new PreviewWindowContext{this};
    HWND hwnd = CreateWindowExW(
        0,
        kPreviewClassName,
        L"CrossFire Reborn — 3D Preview (FSR 1.0 EASU + RCAS) | [Space] Split-Screen | [Esc] Close",
        WS_OVERLAPPEDWINDOW | WS_VISIBLE,
        CW_USEDEFAULT, CW_USEDEFAULT,
        rc.right - rc.left, rc.bottom - rc.top,
        nullptr, nullptr, hInst, ctx);

    if (!hwnd) {
        delete ctx;
        open_.store(false);
        return;
    }

    hwnd_ = hwnd;
    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);

    MSG msg{};
    auto lastRenderTime = std::chrono::steady_clock::now() - std::chrono::milliseconds(50);
    auto lastTitleTime = std::chrono::steady_clock::now() - std::chrono::milliseconds(200);

    while (!closing_.load()) {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                closing_.store(true);
                break;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (closing_.load()) break;

        // Throttle 3D preview generation to <= 60 Hz (>= 16.6 ms) on the Preview UI thread
        // so TestRenderer::liveRenderLoop() is NEVER stalled or starved by CPU raytracing!
        auto now = std::chrono::steady_clock::now();
        bool shouldRender = std::chrono::duration<double, std::milli>(now - lastRenderTime).count() >= 16.6;

        PreviewHudState hudSnap{};
        uint32_t frameSnap = 0;
        bool gotFrame = false;
        if (shouldRender) {
            std::lock_guard<std::mutex> lock(frameMutex_);
            if (hasNewFrame_) {
                hudSnap = latestHud_;
                frameSnap = latestFrameIndex_;
                hasNewFrame_ = false;
                gotFrame = true;
            }
        }

        if (gotFrame) {
            lastRenderTime = now;
            renderDetailed3DSceneFrame(frameSnap, hudSnap);

            // Update window title at ~5 Hz to avoid DWM title-bar repaint overhead
            if (!pendingTitle_.empty() &&
                std::chrono::duration<double, std::milli>(now - lastTitleTime).count() >= 200.0) {
                SetWindowTextW(hwnd, utf8ToWide(pendingTitle_).c_str());
                lastTitleTime = now;
            }

            if (!presentBgra_.empty() && presentWidth_ > 0 && presentHeight_ > 0) {
                RECT client{};
                GetClientRect(hwnd, &client);
                int cw = std::max<int>(1, client.right - client.left);
                int ch = std::max<int>(1, client.bottom - client.top);

                HDC hdc = GetDC(hwnd);
                if (hdc) {
                    BITMAPINFO bmi{};
                    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                    bmi.bmiHeader.biWidth = static_cast<LONG>(presentWidth_);
                    bmi.bmiHeader.biHeight = -static_cast<LONG>(presentHeight_); // Top-down DIB
                    bmi.bmiHeader.biPlanes = 1;
                    bmi.bmiHeader.biBitCount = 32;
                    bmi.bmiHeader.biCompression = BI_RGB;

                    SetStretchBltMode(hdc, COLORONCOLOR);
                    StretchDIBits(
                        hdc,
                        0, 0, cw, ch,
                        0, 0, static_cast<int>(presentWidth_), static_cast<int>(presentHeight_),
                        presentBgra_.data(), &bmi, DIB_RGB_COLORS, SRCCOPY);

                    // Crisp lightweight HUD labels on top corners (Split-Screen indicator & mode)
                    SetBkMode(hdc, OPAQUE);
                    SetBkColor(hdc, RGB(14, 21, 34));
                    SetTextColor(hdc, RGB(236, 242, 250));
                    if (!hudOverlayLeft_.empty()) {
                        std::wstring wl = utf8ToWide(hudOverlayLeft_);
                        TextOutW(hdc, 14, 12, wl.c_str(), static_cast<int>(wl.size()));
                    }
                    if (!hudOverlayRight_.empty()) {
                        SetTextColor(hdc, RGB(56, 207, 255));
                        std::wstring wr = utf8ToWide(hudOverlayRight_);
                        SIZE sz{};
                        GetTextExtentPoint32W(hdc, wr.c_str(), static_cast<int>(wr.size()), &sz);
                        TextOutW(hdc, std::max<int>(14, cw - sz.cx - 14), 12, wr.c_str(), static_cast<int>(wr.size()));
                    }
                    ReleaseDC(hwnd, hdc);
                }
            }
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(4));
    }

    hwnd_ = nullptr;
    delete ctx;
    open_.store(false);

    std::function<void()> cb;
    {
        std::lock_guard<std::mutex> lock(cbMutex_);
        cb = onClosed_;
    }
    if (cb) cb();
}

void PreviewWindow::presentFrame(uint32_t frameIndex, const PreviewHudState& hud) {
    if (!open_.load()) return;
    // O(1) non-blocking handoff: liveRenderLoop() only posts the latest HUD state;
    // the PreviewWindow UI thread throttles actual 3D rendering to <= 60 Hz independently.
    std::lock_guard<std::mutex> lock(frameMutex_);
    latestHud_ = hud;
    latestFrameIndex_ = frameIndex;
    hasNewFrame_ = true;
}

void PreviewWindow::renderDetailed3DSceneFrame(uint32_t frameIndex, const PreviewHudState& hud) {
    // Reuse member buffers on the UI thread (zero per-frame heap allocations!)
    const uint32_t outW = 960;
    const uint32_t outH = 540;
    const double scale = fsr1ScaleFactor(hud.fsrPreset);
    const uint32_t intW = std::max<uint32_t>(160u, static_cast<uint32_t>(std::round(outW * scale)));
    const uint32_t intH = std::max<uint32_t>(90u, static_cast<uint32_t>(std::round(outH * scale)));

    internalRgba_.resize(static_cast<size_t>(intW) * intH);
    auto& localInt = internalRgba_;
    const float t = static_cast<float>(frameIndex) * 0.032f;

    // Camera gently orbits the 3D scene
    const Vec3 ro{std::sin(t * 0.45f) * 1.15f, 1.35f + 0.15f * std::sin(t * 0.7f), -4.6f};
    const Vec3 lightBlue{-2.6f + std::cos(t * 1.1f) * 1.4f, 2.4f, -1.2f + std::sin(t * 1.1f) * 1.2f};
    const Vec3 lightRed{2.6f + std::sin(t * 0.9f) * 1.4f, 2.1f, -0.8f + std::cos(t * 0.9f) * 1.2f};

    // Scene geometry: two spheres (GPU 0 blue metallic & GPU 1 crimson metallic) + sharp architectural pillars
    const Vec3 sph0{-1.05f, 0.85f + 0.18f * std::sin(t * 1.6f), 0.25f};
    const Vec3 sph1{1.05f, 0.85f + 0.18f * std::cos(t * 1.6f), 0.25f};
    const Vec3 boxCenterMin{-0.42f, 0.0f, 1.35f};
    const Vec3 boxCenterMax{0.42f, 2.15f, 2.15f};
    const Vec3 boxLeftMin{-2.55f, 0.0f, 0.9f};
    const Vec3 boxLeftMax{-1.95f, 1.85f, 1.5f};
    const Vec3 boxRightMin{1.95f, 0.0f, 0.9f};
    const Vec3 boxRightMax{2.55f, 1.85f, 1.5f};

    const float aspect = static_cast<float>(intW) / static_cast<float>(intH);

    // 1) Render detailed 3D scene at internal resolution (intW x intH)
    for (uint32_t y = 0; y < intH; ++y) {
        const float v = (1.0f - 2.0f * (static_cast<float>(y) + 0.5f) / static_cast<float>(intH));
        for (uint32_t x = 0; x < intW; ++x) {
            const float u = (2.0f * (static_cast<float>(x) + 0.5f) / static_cast<float>(intW) - 1.0f) * aspect;
            Vec3 rd = norm3({u * 0.72f, v * 0.72f - 0.14f, 1.0f});

            float bestT = 1e9f;
            Vec3 bestN{0.0f, 1.0f, 0.0f};
            Vec3 baseCol{0.04f, 0.07f, 0.12f};
            float specPow = 24.0f;
            bool hit = false;

            // Perspective checkerboard floor (y = 0) with crisp grid lines — ideal for judging FSR 1 sharpness
            if (rd.y < -0.002f) {
                float tf = -ro.y / rd.y;
                if (tf > 0.05f && tf < 45.0f) {
                    bestT = tf;
                    bestN = {0.0f, 1.0f, 0.0f};
                    Vec3 p = ro + rd * tf;
                    int cx = static_cast<int>(std::floor(p.x * 1.4f));
                    int cz = static_cast<int>(std::floor(p.z * 1.4f));
                    bool checker = ((cx + cz) & 1) == 0;
                    float gx = std::fabs(p.x * 1.4f - std::round(p.x * 1.4f));
                    float gz = std::fabs(p.z * 1.4f - std::round(p.z * 1.4f));
                    bool gridLine = (gx < 0.032f || gz < 0.032f);

                    float fade = clampf(1.0f - tf * 0.032f, 0.08f, 1.0f);
                    if (gridLine) {
                        baseCol = {0.16f * fade, 0.34f * fade, 0.52f * fade};
                    } else if (checker) {
                        baseCol = {0.15f * fade, 0.19f * fade, 0.25f * fade};
                    } else {
                        baseCol = {0.06f * fade, 0.08f * fade, 0.12f * fade};
                    }
                    specPow = 18.0f;
                    hit = true;
                }
            }

            float th = 0.0f;
            Vec3 nh{};
            if (hitSphere(ro, rd, sph0, 0.72f, th, nh) && th < bestT) {
                bestT = th; bestN = nh; hit = true; specPow = 54.0f;
                // Crisp latitude/longitude technical bands on GPU 0 sphere
                float stripe = std::sin(nh.y * 28.0f + t * 2.0f) > 0.78f ? 1.35f : 1.0f;
                baseCol = {0.10f * stripe, 0.48f * stripe, 0.92f * stripe};
            }
            if (hitSphere(ro, rd, sph1, 0.72f, th, nh) && th < bestT) {
                bestT = th; bestN = nh; hit = true; specPow = 54.0f;
                float stripe = std::sin(nh.y * 28.0f - t * 2.0f) > 0.78f ? 1.35f : 1.0f;
                baseCol = {0.90f * stripe, 0.20f * stripe, 0.32f * stripe};
            }
            if (hitBox(ro, rd, boxCenterMin, boxCenterMax, th, nh) && th < bestT) {
                bestT = th; bestN = nh; hit = true; specPow = 40.0f;
                Vec3 p = ro + rd * th;
                // Fine horizontal louver slits on central monolith to showcase EASU/RCAS edge crispness
                bool slit = std::fmod(std::fabs(p.y * 12.0f), 1.0f) < 0.22f;
                baseCol = slit ? Vec3{0.55f, 0.78f, 0.95f} : Vec3{0.16f, 0.20f, 0.27f};
            }
            if (hitBox(ro, rd, boxLeftMin, boxLeftMax, th, nh) && th < bestT) {
                bestT = th; bestN = nh; hit = true; specPow = 32.0f;
                Vec3 p = ro + rd * th;
                bool band = std::fmod(std::fabs((p.x + p.y) * 6.0f), 1.0f) < 0.16f;
                baseCol = band ? Vec3{0.20f, 0.65f, 1.0f} : Vec3{0.11f, 0.16f, 0.24f};
            }
            if (hitBox(ro, rd, boxRightMin, boxRightMax, th, nh) && th < bestT) {
                bestT = th; bestN = nh; hit = true; specPow = 32.0f;
                Vec3 p = ro + rd * th;
                bool band = std::fmod(std::fabs((p.x - p.y) * 6.0f), 1.0f) < 0.16f;
                baseCol = band ? Vec3{0.96f, 0.28f, 0.40f} : Vec3{0.20f, 0.12f, 0.16f};
            }

            Vec3 col{};
            if (!hit) {
                // Smooth horizon sky gradient with subtle blue/red ambient glow
                float sky = clampf(rd.y * 1.4f + 0.22f, 0.0f, 1.0f);
                col = {0.03f + 0.04f * (1.0f - sky), 0.06f + 0.05f * (1.0f - sky), 0.12f + 0.08f * (1.0f - sky)};
            } else {
                Vec3 p = ro + rd * bestT;
                Vec3 viewDir = rd * -1.0f;

                Vec3 l0 = norm3(lightBlue - p);
                Vec3 l1 = norm3(lightRed - p);
                float d0 = std::max(0.0f, dot3(bestN, l0));
                float d1 = std::max(0.0f, dot3(bestN, l1));

                Vec3 h0 = norm3(l0 + viewDir);
                Vec3 h1 = norm3(l1 + viewDir);
                float s0 = std::pow(std::max(0.0f, dot3(bestN, h0)), specPow);
                float s1 = std::pow(std::max(0.0f, dot3(bestN, h1)), specPow);

                col.x = baseCol.x * (0.24f + 0.45f * d0 + 0.95f * d1) + 0.18f * s0 + 0.75f * s1;
                col.y = baseCol.y * (0.24f + 0.78f * d0 + 0.35f * d1) + 0.65f * s0 + 0.22f * s1;
                col.z = baseCol.z * (0.26f + 1.00f * d0 + 0.38f * d1) + 0.95f * s0 + 0.28f * s1;
            }

            // Soft filmic tone-map
            col.x = col.x / (1.0f + col.x * 0.45f);
            col.y = col.y / (1.0f + col.y * 0.45f);
            col.z = col.z / (1.0f + col.z * 0.45f);
            localInt[static_cast<size_t>(y) * intW + x] = packBgra(col.x, col.y, col.z);
        }
    }

    // 2) Upscale internal (intW x intH) -> display (outW x outH):
    //    Left half (when Split-Screen ON): standard Bilinear upscale
    //    Right half (or full frame when Split-Screen OFF & FSR ON): FSR 1.0 EASU (edge-adaptive) + RCAS sharpening
    easuRgba_.resize(static_cast<size_t>(outW) * outH);
    presentBgra_.resize(static_cast<size_t>(outW) * outH);
    auto& easuBuf = easuRgba_;
    auto& finalBuf = presentBgra_;

    const bool split = splitCompare_.load() && (hud.fsrPreset != Fsr1Preset::Off);
    const bool applyFsr = (hud.fsrPreset != Fsr1Preset::Off);
    const uint32_t splitX = outW / 2u;

    auto sampleClamped = [&](int sx, int sy, float& r, float& g, float& b) {
        int cx = std::clamp(sx, 0, static_cast<int>(intW) - 1);
        int cy = std::clamp(sy, 0, static_cast<int>(intH) - 1);
        unpackBgra(localInt[static_cast<size_t>(cy) * intW + static_cast<size_t>(cx)], r, g, b);
    };

    const float scaleX = static_cast<float>(intW) / static_cast<float>(outW);
    const float scaleY = static_cast<float>(intH) / static_cast<float>(outH);

    // Pass 1: Bilinear (left) / EASU Edge-Adaptive Spatial Upsampling (right or full)
    for (uint32_t y = 0; y < outH; ++y) {
        const float fy = (static_cast<float>(y) + 0.5f) * scaleY - 0.5f;
        const int iy = static_cast<int>(std::floor(fy));
        const float wy = fy - static_cast<float>(iy);

        for (uint32_t x = 0; x < outW; ++x) {
            const float fx = (static_cast<float>(x) + 0.5f) * scaleX - 0.5f;
            const int ix = static_cast<int>(std::floor(fx));
            const float wx = fx - static_cast<float>(ix);

            float r00, g00, b00, r10, g10, b10, r01, g01, b01, r11, g11, b11;
            sampleClamped(ix, iy, r00, g00, b00);
            sampleClamped(ix + 1, iy, r10, g10, b10);
            sampleClamped(ix, iy + 1, r01, g01, b01);
            sampleClamped(ix + 1, iy + 1, r11, g11, b11);

            const bool useEasu = applyFsr && (!split || x >= splitX);
            float wxf = wx;
            float wyf = wy;
            if (useEasu) {
                // Edge-adaptive S-curve sharpening of subpixel weights (approximates EASU directional kernel)
                float grad = std::fabs(lumaOf(r10, g10, b10) - lumaOf(r00, g00, b00)) +
                             std::fabs(lumaOf(r01, g01, b01) - lumaOf(r00, g00, b00));
                float steep = clampf(grad * 3.5f, 0.0f, 1.0f);
                float sx = wx * wx * (3.0f - 2.0f * wx);
                float sy = wy * wy * (3.0f - 2.0f * wy);
                wxf = wx * (1.0f - steep) + sx * steep;
                wyf = wy * (1.0f - steep) + sy * steep;
            }

            float r0 = r00 + (r10 - r00) * wxf;
            float g0 = g00 + (g10 - g00) * wxf;
            float b0 = b00 + (b10 - b00) * wxf;
            float r1 = r01 + (r11 - r01) * wxf;
            float g1 = g01 + (g11 - g01) * wxf;
            float b1 = b01 + (b11 - b01) * wxf;

            easuBuf[static_cast<size_t>(y) * outW + x] =
                packBgra(r0 + (r1 - r0) * wyf, g0 + (g1 - g0) * wyf, b0 + (b1 - b0) * wyf);
        }
    }

    // Pass 2: RCAS (Robust Contrast-Adaptive Sharpening) on FSR region + crisp Split-Screen divider
    const float sharp = clampf(hud.rcasSharpness, 0.0f, 1.0f) * 0.95f;
    for (uint32_t y = 0; y < outH; ++y) {
        for (uint32_t x = 0; x < outW; ++x) {
            const size_t idx = static_cast<size_t>(y) * outW + x;
            if (split && (x == splitX || x + 1 == splitX)) {
                finalBuf[idx] = packBgra(0.22f, 0.82f, 1.0f); // Crisp cyan split line
                continue;
            }

            const bool useRcas = applyFsr && (!split || x > splitX) &&
                                 x > 0 && x + 1 < outW && y > 0 && y + 1 < outH;
            if (!useRcas) {
                finalBuf[idx] = easuBuf[idx];
                continue;
            }

            float cr, cg, cb, lr, lg, lb, rr, rg, rb, ur, ug, ub, dr, dg, db;
            unpackBgra(easuBuf[idx], cr, cg, cb);
            unpackBgra(easuBuf[idx - 1], lr, lg, lb);
            unpackBgra(easuBuf[idx + 1], rr, rg, rb);
            unpackBgra(easuBuf[idx - outW], ur, ug, ub);
            unpackBgra(easuBuf[idx + outW], dr, dg, db);

            float avgR = 0.25f * (lr + rr + ur + dr);
            float avgG = 0.25f * (lg + rg + ug + dg);
            float avgB = 0.25f * (lb + rb + ub + db);

            float minL = std::min({lumaOf(cr, cg, cb), lumaOf(lr, lg, lb), lumaOf(rr, rg, rb), lumaOf(ur, ug, ub), lumaOf(dr, dg, db)});
            float maxL = std::max({lumaOf(cr, cg, cb), lumaOf(lr, lg, lb), lumaOf(rr, rg, rb), lumaOf(ur, ug, ub), lumaOf(dr, dg, db)});
            float contrast = maxL - minL;
            float w = sharp * clampf(1.0f - contrast * 0.65f, 0.15f, 1.0f);

            float outR = clampf(cr + (cr - avgR) * w, 0.0f, 1.0f);
            float outG = clampf(cg + (cg - avgG) * w, 0.0f, 1.0f);
            float outB = clampf(cb + (cb - avgB) * w, 0.0f, 1.0f);
            finalBuf[idx] = packBgra(outR, outG, outB);
        }
    }

    std::ostringstream titleOss;
    titleOss << std::fixed << std::setprecision(1)
             << "CrossFire Reborn 3D Preview  |  " << hud.modeName
             << "  |  " << hud.internalWidth << "x" << hud.internalHeight
             << " -> " << hud.outputWidth << "x" << hud.outputHeight
             << "  |  " << hud.fps << " FPS (" << std::setprecision(2) << hud.frameTimeMs << " мс)"
             << "  |  FSR 1: " << hud.fsrPresetName
             << (split ? "  |  Split: Bilinear / FSR 1" : "");

    std::string leftLabel = split
        ? ("  ЛЕВАЯ: Bilinear (" + std::to_string(hud.internalWidth) + "x" + std::to_string(hud.internalHeight) + ")  ")
        : ("  " + hud.modeName + " • " + std::to_string(hud.internalWidth) + "x" + std::to_string(hud.internalHeight) + "  ");
    std::string rightLabel = split
        ? ("  ПРАВАЯ: FSR 1.0 " + hud.fsrPresetName + " (EASU + RCAS)  ")
        : (applyFsr ? ("  FSR 1.0: " + hud.fsrPresetName + " (EASU + RCAS)  ") : "  Native 100%  ");

    presentWidth_ = outW;
    presentHeight_ = outH;
    pendingTitle_ = titleOss.str();
    hudOverlayLeft_ = std::move(leftLabel);
    hudOverlayRight_ = std::move(rightLabel);
}

} // namespace cfr
