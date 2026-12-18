// post-DLSS sharpen: center pushed away from its 4 axial neighbors, clamped to their min/max (no halos).
// locals aren't const on purpose, wine d3dcompiler_47 (vkd3d) built shaders that wrote nothing
Texture2D<float4> sourceColor : register(t0);
RWTexture2D<float3> convertedColor : register(u0);

cbuffer SharpenConstants : register(b0)
{
    float strength;
    float3 padding;
};

[numthreads(8, 8, 1)]
void main(uint3 thread : SV_DispatchThreadID)
{
    uint width;
    uint height;
    sourceColor.GetDimensions(width, height);
    if (thread.x >= width || thread.y >= height)
        return;
    int2 position = int2(thread.xy);
    int2 maximum = int2(width, height) - 1;
    float3 center = sourceColor.Load(int3(position, 0)).rgb;
    float3 north = sourceColor.Load(int3(clamp(position + int2(0, -1), int2(0, 0), maximum), 0)).rgb;
    float3 south = sourceColor.Load(int3(clamp(position + int2(0, 1), int2(0, 0), maximum), 0)).rgb;
    float3 west = sourceColor.Load(int3(clamp(position + int2(-1, 0), int2(0, 0), maximum), 0)).rgb;
    float3 east = sourceColor.Load(int3(clamp(position + int2(1, 0), int2(0, 0), maximum), 0)).rgb;
    float3 localMinimum = min(center, min(min(north, south), min(west, east)));
    float3 localMaximum = max(center, max(max(north, south), max(west, east)));
    float3 localAverage = (north + south + west + east) * 0.25;
    float3 sharpened = center + (center - localAverage) * strength;
    // ISTemporalAA writes RTV1 with mad_sat, later effects expect that range
    convertedColor[thread.xy] = saturate(clamp(sharpened, localMinimum, localMaximum));
}
