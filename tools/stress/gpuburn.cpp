// gpuburn - saturates the GPU's 3D engine with an expensive pixel shader on an offscreen 4K target,
// to simulate After Effects / Premiere GPU renders while benchmarking Glimpse.
//   gpuburn.exe [seconds=60] [iterations=400]
#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstdlib>
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "d3dcompiler.lib")
using Microsoft::WRL::ComPtr;

static const char* kShader = R"(
cbuffer C : register(b0) { uint iters; float t; float2 pad; };
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 p = float2((id << 1) & 2, id & 2);
    return float4(p * float2(2, -2) + float2(-1, 1), 0, 1);
}
float4 ps(float4 pos : SV_Position) : SV_Target {
    float2 z = pos.xy / 3840.0, c = float2(-0.8 + 0.1 * sin(t), 0.156);
    float acc = 0;
    [loop] for (uint i = 0; i < iters; ++i) {
        z = float2(z.x * z.x - z.y * z.y, 2 * z.x * z.y) + c;
        acc += exp(-length(z));
        z = frac(z * 0.5 + 0.5) * 2 - 1;
    }
    return float4(acc * 0.001, acc * 0.0005, sin(acc), 1);
}
)";

int main(int argc, char** argv) {
    int seconds = argc > 1 ? atoi(argv[1]) : 60;
    UINT iters = argc > 2 ? (UINT)atoi(argv[2]) : 400;
    ComPtr<ID3D11Device> dev; ComPtr<ID3D11DeviceContext> ctx;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx))) {
        printf("no D3D11 device\n"); return 1;
    }
    ComPtr<ID3DBlob> vsb, psb, err;
    if (FAILED(D3DCompile(kShader, strlen(kShader), nullptr, nullptr, nullptr, "vs", "vs_5_0", 0, 0, &vsb, &err)) ||
        FAILED(D3DCompile(kShader, strlen(kShader), nullptr, nullptr, nullptr, "ps", "ps_5_0", 0, 0, &psb, &err))) {
        printf("shader error: %s\n", err ? (const char*)err->GetBufferPointer() : "?"); return 1;
    }
    ComPtr<ID3D11VertexShader> vs; ComPtr<ID3D11PixelShader> ps;
    dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs);
    dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps);
    D3D11_TEXTURE2D_DESC td{3840, 2160, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, 0};
    ComPtr<ID3D11Texture2D> tex; ComPtr<ID3D11RenderTargetView> rtv;
    dev->CreateTexture2D(&td, nullptr, &tex);
    dev->CreateRenderTargetView(tex.Get(), nullptr, &rtv);
    struct CB { UINT iters; float t; float pad[2]; } cb{iters, 0, {}};
    D3D11_BUFFER_DESC bd{sizeof(CB), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    ComPtr<ID3D11Buffer> cbuf; dev->CreateBuffer(&bd, nullptr, &cbuf);
    D3D11_VIEWPORT vp{0, 0, 3840, 2160, 0, 1};
    D3D11_QUERY_DESC qd{D3D11_QUERY_EVENT, 0}; ComPtr<ID3D11Query> q; dev->CreateQuery(&qd, &q);
    ULONGLONG end = GetTickCount64() + (ULONGLONG)seconds * 1000;
    int frames = 0;
    printf("gpuburn: %d s, %u iterations/pixel at 3840x2160\n", seconds, iters);
    while (GetTickCount64() < end) {
        cb.t += 0.01f;
        ctx->UpdateSubresource(cbuf.Get(), 0, nullptr, &cb, 0, 0);
        ctx->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        ctx->RSSetViewports(1, &vp);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(vs.Get(), nullptr, 0);
        ctx->PSSetShader(ps.Get(), nullptr, 0);
        ctx->PSSetConstantBuffers(0, 1, cbuf.GetAddressOf());
        for (int i = 0; i < 4; ++i) ctx->Draw(3, 0);
        ctx->End(q.Get());
        while (ctx->GetData(q.Get(), nullptr, 0, 0) == S_FALSE) Sleep(0);  // keep the queue full but bounded
        ++frames;
    }
    printf("gpuburn: done, %d batches\n", frames);
    return 0;
}
