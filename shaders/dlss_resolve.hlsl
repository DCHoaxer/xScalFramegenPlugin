// supersample resolve: Lanczos2 over 4x4 texels, weights normalized by their sum.
// locals aren't const on purpose, wine d3dcompiler_47 (vkd3d) built shaders that wrote nothing
Texture2D<float4> sourceColor : register(t0);
RWTexture2D<float3> resolvedColor : register(u0);

cbuffer ResolveDimensions : register(b0)
{
    uint2 sourceDimensions;
    uint2 targetDimensions;
};

float sinc(float value)
{
    if (abs(value) < 0.0001)
        return 1.0;
    float angle = 3.14159265359 * value;
    return sin(angle) / angle;
}

float lanczos2(float value)
{
    if (abs(value) >= 2.0)
        return 0.0;
    return sinc(value) * sinc(value * 0.5);
}

[numthreads(8, 8, 1)]
void main(uint3 thread : SV_DispatchThreadID)
{
    if (thread.x >= targetDimensions.x || thread.y >= targetDimensions.y)
        return;
    float2 position = (float2(thread.xy) + 0.5) *
        float2(sourceDimensions) / float2(targetDimensions) - 0.5;
    int2 base = int2(floor(position));
    int2 maximum = int2(sourceDimensions) - 1;
    float3 accumulated = 0.0;
    float totalWeight = 0.0;
    [unroll]
    for (int y = -1; y <= 2; ++y) {
        [unroll]
        for (int x = -1; x <= 2; ++x) {
            int2 texel = base + int2(x, y);
            float2 distance = float2(texel) - position;
            float weight = lanczos2(distance.x) * lanczos2(distance.y);
            accumulated += sourceColor.Load(int3(clamp(texel, int2(0, 0), maximum), 0)).rgb * weight;
            totalWeight += weight;
        }
    }
    resolvedColor[thread.xy] = accumulated / max(totalWeight, 0.0001);
}
