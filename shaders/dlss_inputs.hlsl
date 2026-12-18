Texture2D<float4> sourceColor : register(t0);
Texture2D<float> sourceDepth : register(t1);
Texture2D<float2> sourceMotion : register(t2);
RWTexture2D<float4> convertedColor : register(u0);
RWTexture2D<float> convertedDepth : register(u1);
RWTexture2D<float2> convertedMotion : register(u2);

cbuffer ConversionDimensions : register(b0)
{
    uint2 renderDimensions;
    uint2 outputDimensions;
};

// game packs motion into 10-bit UNORM, so its vectors step ~0.25 render px. depth-rebuilt camera
// motion replaces a vector only within tolerancePixels on both axes; moving objects and
// first-person geometry keep the game's vector
cbuffer CameraMotion : register(b1)
{
    // Unjittered current clip to previous clip, row-vector convention.
    row_major float4x4 clipToPreviousClip;
    float2 clipJitter;
    float tolerancePixels;
    uint refineMotion;
};

[numthreads(8, 8, 1)]
void main(uint3 thread : SV_DispatchThreadID)
{
    if (thread.x >= renderDimensions.x || thread.y >= renderDimensions.y)
        return;
    const float depth = sourceDepth.Load(int3(thread.xy, 0));
    float2 motion = sourceMotion.Load(int3(thread.xy, 0));
    convertedColor[thread.xy] = sourceColor.Load(int3(thread.xy, 0));
    convertedDepth[thread.xy] = depth;
    if (refineMotion != 0) {
        const float2 size = float2(renderDimensions);
        const float2 uv = (float2(thread.xy) + 0.5) / size;
        // engine adds clipJitter to NDC after projection, take it off to match the game's vectors
        const float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0) - clipJitter;
        const float4 previousClip = mul(float4(ndc, depth, 1.0), clipToPreviousClip);
        if (previousClip.w > 0.0) {
            const float2 delta = previousClip.xy / previousClip.w - ndc;
            // same layout as the game's vectors: UV delta current to previous, Y down
            const float2 cameraMotion = float2(delta.x * 0.5, -delta.y * 0.5);
            const float2 difference = abs(cameraMotion - motion) * size;
            if (all(isfinite(cameraMotion)) && all(difference <= tolerancePixels))
                motion = cameraMotion;
        }
    }
    convertedMotion[thread.xy] = motion;
}
