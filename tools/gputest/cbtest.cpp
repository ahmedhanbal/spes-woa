// cbtest: constant buffers of 2 to 20 rows, every row read with an index computed in the pixel shader (dyn) and in the vertex shader (vs).
// Prints the rows that come back wrong. Exit code 0 = all correct. Build: cl /EHsc cbtest.cpp d3d11.lib d3dcompiler.lib
#include <d3d11.h>
#include <d3dcompiler.h>
#include <stdio.h>

static const char g_src[] =
    "cbuffer c { float4 t[N]; };"
    "void vs(uint id : SV_VertexID, out float4 p : SV_Position) { p = float4(id == 2 ? 3 : -1, id == 1 ? 3 : -1, 0, 1); }"
    "float4 ps(float4 p : SV_Position) : SV_Target { return t[min((uint)p.x, N - 1)]; }"
    "void vs2(uint id : SV_VertexID, uint inst : SV_InstanceID, out float4 p : SV_Position, nointerpolation out float4 a : COLOR) {"
    "  float x = ((id & 1) + inst) / 16.0 - 1; p = float4(x, (id >> 1) ? 1 : -1, 0, 1); a = t[inst]; }"
    "float4 ps2(float4 p : SV_Position, nointerpolation float4 a : COLOR) : SV_Target { return a; }";

#define CHECK(x) do { HRESULT hr_ = (x); if (FAILED(hr_)) { printf("%s: %08lx\n", #x, hr_); return 2; } } while (0)

int main(void)
{
    ID3D11Device *d; ID3D11DeviceContext *c; D3D_FEATURE_LEVEL want = D3D_FEATURE_LEVEL_10_0, fl;
    CHECK(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &want, 1, D3D11_SDK_VERSION, &d, &fl, &c));
    D3D11_TEXTURE2D_DESC td = { 32, 4, 1, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, 0 };
    ID3D11Texture2D *rt, *st; ID3D11RenderTargetView *rtv;
    CHECK(d->CreateTexture2D(&td, nullptr, &rt)); CHECK(d->CreateRenderTargetView(rt, nullptr, &rtv));
    td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    CHECK(d->CreateTexture2D(&td, nullptr, &st));
    D3D11_RASTERIZER_DESC rd = { D3D11_FILL_SOLID, D3D11_CULL_NONE }; rd.DepthClipEnable = TRUE;
    ID3D11RasterizerState *rs; CHECK(d->CreateRasterizerState(&rd, &rs)); c->RSSetState(rs);
    D3D11_VIEWPORT vp = { 0, 0, 32, 4, 0, 1 }; int total = 0;
    for (int stage = 0; stage < 2; stage++) for (int n = 2; n <= 20; n++) {
        char num[8]; sprintf(num, "%d", n); D3D_SHADER_MACRO mac[] = { { "N", num }, { nullptr, nullptr } };
        ID3DBlob *vb, *pb, *e = nullptr; ID3D11VertexShader *vs; ID3D11PixelShader *ps; ID3D11Buffer *cb;
        CHECK(D3DCompile(g_src, sizeof(g_src) - 1, nullptr, mac, nullptr, stage ? "vs2" : "vs", "vs_4_0", 0, 0, &vb, &e));
        CHECK(D3DCompile(g_src, sizeof(g_src) - 1, nullptr, mac, nullptr, stage ? "ps2" : "ps", "ps_4_0", 0, 0, &pb, &e));
        CHECK(d->CreateVertexShader(vb->GetBufferPointer(), vb->GetBufferSize(), nullptr, &vs));
        CHECK(d->CreatePixelShader(pb->GetBufferPointer(), pb->GetBufferSize(), nullptr, &ps));
        float k[20][4]; for (int i = 0; i < 20; i++) for (int j = 0; j < 4; j++) k[i][j] = (float)(i * 10 + j + 1);
        D3D11_BUFFER_DESC bd = { (UINT)n * 16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0 };
        D3D11_SUBRESOURCE_DATA init = { k, 0, 0 }; CHECK(d->CreateBuffer(&bd, &init, &cb));
        float clear[4] = { -7, -7, -7, -7 }; c->ClearRenderTargetView(rtv, clear); c->OMSetRenderTargets(1, &rtv, nullptr); c->RSSetViewports(1, &vp);
        c->VSSetShader(vs, nullptr, 0); c->PSSetShader(ps, nullptr, 0); c->VSSetConstantBuffers(0, 1, &cb); c->PSSetConstantBuffers(0, 1, &cb);
        c->IASetPrimitiveTopology(stage ? D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP : D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        if (stage) c->DrawInstanced(4, n, 0, 0); else c->Draw(3, 0);
        c->CopyResource(st, rt); D3D11_MAPPED_SUBRESOURCE m; CHECK(c->Map(st, 0, D3D11_MAP_READ, 0, &m));
        float *row = (float *)((char *)m.pData + 2 * m.RowPitch); int bad = 0;
        for (int i = 0; i < n; i++) if (row[i * 4] != k[i][0] || row[i * 4 + 1] != k[i][1] || row[i * 4 + 2] != k[i][2] || row[i * 4 + 3] != k[i][3]) {
            if (!bad++) printf("%s, %2d rows: wrong", stage ? "vs " : "dyn", n);
            printf(" [%d]=%g,%g,%g,%g", i, row[i * 4], row[i * 4 + 1], row[i * 4 + 2], row[i * 4 + 3]);
        }
        if (bad) printf("\n"); total += bad; c->Unmap(st, 0);
    }
    printf("cbtest: %d wrong rows: %s\n", total, total ? "WRONG" : "OK");
    return total ? 1 : 0;
}
