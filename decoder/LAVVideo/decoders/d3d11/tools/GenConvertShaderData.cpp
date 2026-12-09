// Generates ConvertShaderData.h from ConvertShader.hlsl and the blue noise map
#include <windows.h>
#include <d3dcompiler.h>
#include <stdio.h>
#include <stdint.h>
#include <vector>
#pragma comment(lib, "d3dcompiler.lib")
static void dump(FILE *o, const char *name, const void *data, size_t n)
{
    const uint8_t *p = (const uint8_t *)data;
    fprintf(o, "static const BYTE %s[%zu] = {", name, n);
    for (size_t i = 0; i < n; i++)
        fprintf(o, "%s0x%02x,", (i % 20) ? " " : "\n    ", p[i]);
    fprintf(o, "\n};\n\n");
}
int wmain(int argc, wchar_t **argv)
{
    if (argc < 4)
        return 2;
    ID3DBlob *vs = nullptr, *ps = nullptr, *err = nullptr;
    const UINT flags = D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_WARNINGS_ARE_ERRORS;
    if (FAILED(D3DCompileFromFile(argv[1], nullptr, nullptr, "VSMain", "vs_4_0", flags, 0, &vs, &err)) ||
        FAILED(D3DCompileFromFile(argv[1], nullptr, nullptr, "PSMain", "ps_4_0", flags, 0, &ps, &err)))
    {
        printf("compile failed: %s\n", err ? (const char *)err->GetBufferPointer() : "?");
        return 1;
    }
    ID3DBlob *svs = nullptr, *sps = nullptr; // without debug and reflection data
    const UINT strip = D3DCOMPILER_STRIP_REFLECTION_DATA | D3DCOMPILER_STRIP_DEBUG_INFO | D3DCOMPILER_STRIP_TEST_BLOBS;
    D3DStripShader(vs->GetBufferPointer(), vs->GetBufferSize(), strip, &svs);
    D3DStripShader(ps->GetBufferPointer(), ps->GetBufferSize(), strip, &sps);
    FILE *in = _wfopen(argv[2], L"rb");
    std::vector<uint16_t> map(64 * 64);
    if (!in || fread(map.data(), 2, map.size(), in) != map.size())
        return 3;
    fclose(in);
    FILE *o = _wfopen(argv[3], L"wb");
    fprintf(o, "/*\n * Generated from ConvertShader.hlsl, do not edit.\n *\n"
               " * The shaders are compiled with D3DCompile (vs_4_0 / ps_4_0, optimization level 3) and stripped of\n"
               " * their reflection data. The threshold map is a 64x64 blue noise pattern made with the void-and-cluster\n"
               " * method: every rank from 0 to 4095 is in it once, stored as (rank * 16 + 8) to fill 16 bits.\n */\n\n"
               "#pragma once\n\n#define CONVERT_THRESHOLD_MAP_SIZE 64\n\n");
    dump(o, "g_ConvertShaderVS", svs->GetBufferPointer(), svs->GetBufferSize());
    dump(o, "g_ConvertShaderPS", sps->GetBufferPointer(), sps->GetBufferSize());
    fprintf(o, "static const uint16_t g_ConvertThresholdMap[CONVERT_THRESHOLD_MAP_SIZE * CONVERT_THRESHOLD_MAP_SIZE] = {");
    for (size_t i = 0; i < map.size(); i++)
        fprintf(o, "%s%5u,", (i % 16) ? " " : "\n    ", (unsigned)map[i]);
    fprintf(o, "\n};\n");
    fclose(o);
    printf("vs %zu bytes, ps %zu bytes\n", svs->GetBufferSize(), sps->GetBufferSize());
    return 0;
}
