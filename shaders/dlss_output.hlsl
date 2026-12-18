Texture2D<float4> sourceColor : register(t0);
RWTexture2D<float3> convertedColor : register(u0);

cbuffer ConversionDimensions : register(b0)
{
    uint2 renderDimensions;
    uint2 outputDimensions;
};

[numthreads(8, 8, 1)]
void main(uint3 thread : SV_DispatchThreadID)
{
    uint width = outputDimensions.x;
    uint height = outputDimensions.y;
    if (thread.x >= width || thread.y >= height)
        return;
    uint sourceWidth;
    uint sourceHeight;
    sourceColor.GetDimensions(sourceWidth, sourceHeight);
    float3 color;
    if (sourceWidth == width && sourceHeight == height) {
        color = sourceColor.Load(int3(thread.xy, 0)).rgb;
    } else {
        // A failed NGX frame still needs a full-sized image before post effects.
        float2 position = (float2(thread.xy) + 0.5) *
            float2(sourceWidth, sourceHeight) / float2(width, height) - 0.5;
        float2 lowerPosition = floor(position);
        float2 weight = position - lowerPosition;
        float2 maximum = float2(sourceWidth, sourceHeight) - 1.0;
        int2 lower = int2(clamp(lowerPosition, float2(0.0, 0.0), maximum));
        int2 upper = int2(clamp(lowerPosition + 1.0, float2(0.0, 0.0), maximum));
        float3 topLeft = sourceColor.Load(int3(lower, 0)).rgb;
        float3 topRight = sourceColor.Load(int3(upper.x, lower.y, 0)).rgb;
        float3 bottomLeft = sourceColor.Load(int3(lower.x, upper.y, 0)).rgb;
        float3 bottomRight = sourceColor.Load(int3(upper, 0)).rgb;
        color = lerp(lerp(topLeft, topRight, weight.x),
            lerp(bottomLeft, bottomRight, weight.x), weight.y);
    }
    // ISTemporalAA writes RTV1 with mad_sat; later effects consume that range.
    convertedColor[thread.xy] = saturate(color);
}
