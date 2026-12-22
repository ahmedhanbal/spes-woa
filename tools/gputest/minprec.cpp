// minprec: draws with min16float shaders, whose extra words the shader parser once took for register numbers (Explorer crash 2026-12-22).
// Expected pixel: (0.25, 0.5, 0.75, 1). Exit code 0 = correct. Build: cl /EHsc minprec.cpp d3d11.lib d3dcompiler.lib
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <stdio.h>

static const char g_src[] =
    "cbuffer c { float4 k; float4 t[4]; };"
    "void vs(uint id : SV_VertexID, out float4 p : SV_Position, out min16float4 a : COLOR, nointerpolation out min16float2 b : TEXCOORD) {"
    "  p = float4(id == 2 ? 3 : -1, id == 1 ? 3 : -1, 0, 1); a = (min16float4)k * (min16float)2; b = min16float2(0.5, 0.5); }"
    "min16float4 ps(float4 p : SV_Position, min16float4 a : COLOR, nointerpolation min16float2 b : TEXCOORD) : SV_Target {"
    "  min16float4 r = -(-a * b.xyxy); return r + (min16float4)t[(uint)p.x & 3]; }";

#define CHECK(x) do { HRESULT hr_ = (x); if (FAILED(hr_)) { printf("%s: %08lx\n", #x, hr_); return 2; } } while (0)

int main(void)
{
    ID3D11Device *d; ID3D11DeviceContext *c; ID3DBlob *vb, *pb, *e = nullptr; D3D_FEATURE_LEVEL fl;
    D3D_FEATURE_LEVEL want = D3D_FEATURE_LEVEL_10_0;
    CHECK(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &want, 1, D3D11_SDK_VERSION, &d, &fl, &c));
    IDXGIDevice *xd; IDXGIAdapter *xa; DXGI_ADAPTER_DESC desc;
    CHECK(d->QueryInterface(&xd)); CHECK(xd->GetAdapter(&xa)); CHECK(xa->GetDesc(&desc));
    printf("adapter: %ls, feature level %x\n", desc.Description, fl);
    CHECK(D3DCompile(g_src, sizeof(g_src) - 1, nullptr, nullptr, nullptr, "vs", "vs_4_0", 0, 0, &vb, &e));
    CHECK(D3DCompile(g_src, sizeof(g_src) - 1, nullptr, nullptr, nullptr, "ps", "ps_4_0", 0, 0, &pb, &e));
    ID3D11VertexShader *vs; ID3D11PixelShader *ps;
    CHECK(d->CreateVertexShader(vb->GetBufferPointer(), vb->GetBufferSize(), nullptr, &vs));
    CHECK(d->CreatePixelShader(pb->GetBufferPointer(), pb->GetBufferSize(), nullptr, &ps));
    float k[20] = { 0.25f, 0.5f, 0.75f, 1.0f };
    D3D11_BUFFER_DESC bd = { sizeof(k), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0 };
    D3D11_SUBRESOURCE_DATA init = { k, 0, 0 }; ID3D11Buffer *cb;
    CHECK(d->CreateBuffer(&bd, &init, &cb));
    D3D11_TEXTURE2D_DESC td = { 64, 64, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, 0 };
    ID3D11Texture2D *rt, *st; ID3D11RenderTargetView *rtv;
    CHECK(d->CreateTexture2D(&td, nullptr, &rt)); CHECK(d->CreateRenderTargetView(rt, nullptr, &rtv));
    td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    CHECK(d->CreateTexture2D(&td, nullptr, &st));
    float clear[4] = { 1, 0, 0, 0 }; D3D11_VIEWPORT vp = { 0, 0, 64, 64, 0, 1 };
    c->ClearRenderTargetView(rtv, clear); c->OMSetRenderTargets(1, &rtv, nullptr); c->RSSetViewports(1, &vp);
    c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    c->VSSetShader(vs, nullptr, 0); c->PSSetShader(ps, nullptr, 0); c->VSSetConstantBuffers(0, 1, &cb); c->PSSetConstantBuffers(0, 1, &cb);
    c->Draw(3, 0); c->CopyResource(st, rt);
    D3D11_MAPPED_SUBRESOURCE m; CHECK(c->Map(st, 0, D3D11_MAP_READ, 0, &m));
    int bad = 0; const int want8[4] = { 64, 128, 191, 255 };
    for (int y = 0; y < 64; y++) for (int x = 0; x < 64; x++) for (int i = 0; i < 4; i++) {
        int v = ((unsigned char *)m.pData)[y * m.RowPitch + x * 4 + i]; if (v < want8[i] - 2 || v > want8[i] + 2) bad++;
    }
    for (int x = 0; bad && x < 8; x++) {
        unsigned char *b = (unsigned char *)m.pData + 32 * m.RowPitch + 4 * x; printf("x=%d: %d %d %d %d\n", x, b[0], b[1], b[2], b[3]);
    }
    unsigned char *q = (unsigned char *)m.pData + 32 * m.RowPitch + 128;
    printf("pixel %d %d %d %d, wrong values %d: %s\n", q[0], q[1], q[2], q[3], bad, bad ? "WRONG" : "OK");
    return bad ? 1 : 0;
}
