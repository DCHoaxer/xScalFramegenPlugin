// Stretches the render-size target the engine drew into over the native-size
// copy Scaleform draws its menu into, with bilinear filtering.
Texture2D<float4> sourceColor : register(t0);
RWTexture2D<float4> layerColor : register(u0);

cbuffer LayerDimensions : register(b0)
{
    uint2 layerDimensions;
    uint2 unused;
};

[numthreads(8, 8, 1)]
void main(uint3 thread : SV_DispatchThreadID)
{
    uint width = layerDimensions.x;
    uint height = layerDimensions.y;
    if (thread.x >= width || thread.y >= height)
        return;
    uint sourceWidth;
    uint sourceHeight;
    sourceColor.GetDimensions(sourceWidth, sourceHeight);
    float2 position = (float2(thread.xy) + 0.5) *
        float2(sourceWidth, sourceHeight) / float2(width, height) - 0.5;
    float2 lowerPosition = floor(position);
    float2 weight = position - lowerPosition;
    float2 maximum = float2(sourceWidth, sourceHeight) - 1.0;
    int2 lower = int2(clamp(lowerPosition, float2(0.0, 0.0), maximum));
    int2 upper = int2(clamp(lowerPosition + 1.0, float2(0.0, 0.0), maximum));
    float4 topLeft = sourceColor.Load(int3(lower, 0));
    float4 topRight = sourceColor.Load(int3(upper.x, lower.y, 0));
    float4 bottomLeft = sourceColor.Load(int3(lower.x, upper.y, 0));
    float4 bottomRight = sourceColor.Load(int3(upper, 0));
    layerColor[thread.xy] = lerp(lerp(topLeft, topRight, weight.x),
        lerp(bottomLeft, bottomRight, weight.x), weight.y);
}
