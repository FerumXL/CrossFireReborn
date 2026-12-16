// Two D3D11 devices, one per adapter (CrossFire OFF): can the second card be used, and what does moving a G-buffer-sized image
// from device B to device A cost through system memory (staging texture -> CPU copy -> upload)?
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <cstdio>
#include <vector>
#include <chrono>
#include <cstring>

static double ms() { using namespace std::chrono; return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count(); }

int main() {
    IDXGIFactory1* fac = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&fac)))) return 1;
    std::vector<IDXGIAdapter1*> ad;
    for (UINT i = 0;; ++i) {
        IDXGIAdapter1* a = nullptr;
        if (fac->EnumAdapters1(i, &a) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_ADAPTER_DESC1 d{};
        a->GetDesc1(&d);
        std::printf("adapter %u: %ls, dedicated VRAM %.0f MB, LUID %08lx-%08lx%s\n", i, d.Description, d.DedicatedVideoMemory / 1048576.0, d.AdapterLuid.HighPart, d.AdapterLuid.LowPart, (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) ? " (software)" : "");
        if (!(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) ad.push_back(a);
    }
    if (ad.size() < 2) { std::printf("fewer than 2 hardware adapters: %zu\n", ad.size()); return 2; }
    ID3D11Device* dev[2] = {}; ID3D11DeviceContext* ctx[2] = {};
    for (int i = 0; i < 2; ++i) {
        D3D_FEATURE_LEVEL fl;
        HRESULT hr = D3D11CreateDevice(ad[i], D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev[i], &fl, &ctx[i]);
        std::printf("device %d: hr 0x%08lx feature level 0x%x\n", i, static_cast<unsigned long>(hr), static_cast<unsigned>(fl));
        if (FAILED(hr)) return 3;
    }
    const UINT W = 1344, H = 756, BYTES = W * H * 4;
    for (int round = 0; round < 3; ++round) {
        // device 1 renders (clears) a colour target, copies it to a staging texture, we move it to device 0
        D3D11_TEXTURE2D_DESC td{};
        td.Width = W; td.Height = H; td.MipLevels = 1; td.ArraySize = 1; td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        ID3D11Texture2D *rt = nullptr, *stg = nullptr, *up = nullptr, *dst = nullptr;
        dev[1]->CreateTexture2D(&td, nullptr, &rt);
        D3D11_TEXTURE2D_DESC sd = td; sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        dev[1]->CreateTexture2D(&sd, nullptr, &stg);
        D3D11_TEXTURE2D_DESC ud = td; ud.Usage = D3D11_USAGE_DEFAULT; ud.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        dev[0]->CreateTexture2D(&ud, nullptr, &dst);
        ID3D11RenderTargetView* rtv = nullptr;
        dev[1]->CreateRenderTargetView(rt, nullptr, &rtv);
        const float col[4] = {0.2f, 0.4f, 0.8f, 1.0f};
        const double t0 = ms();
        ctx[1]->ClearRenderTargetView(rtv, col);
        ctx[1]->CopyResource(stg, rt);
        D3D11_MAPPED_SUBRESOURCE m{};
        const double t1 = ms();
        ctx[1]->Flush();
        HRESULT hr = ctx[1]->Map(stg, 0, D3D11_MAP_READ, 0, &m);   // waits for the GPU
        const double t2 = ms();
        std::vector<unsigned char> buf(BYTES);
        for (UINT y = 0; y < H; ++y) std::memcpy(&buf[static_cast<size_t>(y) * W * 4], static_cast<unsigned char*>(m.pData) + static_cast<size_t>(y) * m.RowPitch, W * 4);
        ctx[1]->Unmap(stg, 0);
        const double t3 = ms();
        ctx[0]->UpdateSubresource(dst, 0, nullptr, buf.data(), W * 4, 0);
        ctx[0]->Flush();
        const double t4 = ms();
        std::printf("round %d: map hr 0x%08lx | GPU1 clear+copy+wait %.2f ms, CPU copy %.2f ms, upload to GPU0 %.2f ms, total %.2f ms for %.1f MB (pixel0 %02x%02x%02x%02x)\n", round, static_cast<unsigned long>(hr), t2 - t1, t3 - t2, t4 - t3, t4 - t0, BYTES / 1048576.0, buf[0], buf[1], buf[2], buf[3]);
        rtv->Release(); rt->Release(); stg->Release(); dst->Release();
    }
    // memory: allocate textures on each device and see per-adapter usage through DXGI
    for (int i = 0; i < 2; ++i) {
        IDXGIAdapter3* a3 = nullptr;
        if (SUCCEEDED(ad[i]->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&a3)))) {
            DXGI_QUERY_VIDEO_MEMORY_INFO vi{};
            a3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &vi);
            std::printf("adapter %d budget %.0f MB, usage %.0f MB\n", i, vi.Budget / 1048576.0, vi.CurrentUsage / 1048576.0);
            a3->Release();
        }
    }
    return 0;
}
