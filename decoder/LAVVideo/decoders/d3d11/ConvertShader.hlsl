/*
 * Conversion of P010/P016 surfaces to a lower bit depth on the GPU (D3D11 copy-back).
 *
 * One pixel shader converts one plane: the luma plane with a R16 view of the surface into the R8 view of a
 * NV12 texture, the chroma plane with the R16G16 view into the R8G8 view. The values are reduced the way the
 * software conversion does it: the code values are scaled down by a power of two (a shift of the bits, which
 * leaves the range of the video alone), a dithering threshold is added, and the fraction is dropped.
 *
 * The thresholds come from a blue noise map, which spreads the error evenly over neighboring pixels.
 *
 * The compiled shaders are in ConvertShaderData.h, which is generated from this file and has to be
 * regenerated when it changes: tools/GenConvertShaderData.cpp compiles it with D3DCompile (vs_4_0 / ps_4_0)
 * and writes the header, with the threshold map made by tools/GenThresholdMap.py.
 */

Texture2DArray<float4> g_Source : register(t0); // one plane of one surface
Texture2D<float> g_Thresholds : register(t1);   // dithering thresholds, 0..1 exclusive

cbuffer ConvertConstants : register(b0)
{
    float g_CodeScale;      // source sample (0..1) to code values of the output bit depth
    float g_CodeMax;        // highest code value of the output bit depth
    float g_TargetScale;    // code values of the output bit depth to the 0..1 range of the target
    float g_DitherAmount;   // 1 to dither, 0 to round to nearest
    int2 g_ThresholdPos0;   // position in the threshold map for the first component (Y, or U)
    int2 g_ThresholdPos1;   // .. for the second component (V)
    int2 g_ThresholdMask;   // size of the threshold map - 1 (a power of two)
    int2 g_Reserved;
};

float4 VSMain(uint id : SV_VertexID) : SV_Position
{
    // one triangle which covers the viewport
    float2 p = float2((id << 1) & 2, id & 2);
    return float4(p * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}

float4 PSMain(float4 pos : SV_Position) : SV_Target
{
    const int2 p = int2(pos.xy);

    // exact code values of the output depth, with the bits which do not fit as the fraction
    const float2 v = g_Source.Load(int4(p, 0, 0)).rg * g_CodeScale;

    float2 t;
    t.x = g_Thresholds.Load(int3((p + g_ThresholdPos0) & g_ThresholdMask, 0));
    t.y = g_Thresholds.Load(int3((p + g_ThresholdPos1) & g_ThresholdMask, 0));
    t = lerp(float2(0.5, 0.5), t, g_DitherAmount);

    const float2 code = min(floor(v + t), g_CodeMax);
    return float4(code * g_TargetScale, 0.0, 1.0);
}
