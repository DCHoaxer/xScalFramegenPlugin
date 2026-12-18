Texture2D<float4> finalColor : register(t0);
Texture2D<float4> hudlessColor : register(t1);
RWTexture2D<float4> uiColor : register(u0);

[numthreads(8, 8, 1)]
void main(uint3 thread : SV_DispatchThreadID)
{
    uint width, height;
    finalColor.GetDimensions(width, height);
    if (thread.x >= width || thread.y >= height)
        return;
    float3 finalRgb = finalColor.Load(int3(thread.xy, 0)).rgb;
    float3 hudlessRgb = hudlessColor.Load(int3(thread.xy, 0)).rgb;
    // opaque difference mask reproduces final RGB, not HUD alpha; translucent edges keep the real background
    bool changed = any(abs(finalRgb - hudlessRgb) > (0.5 / 255.0));
    uiColor[thread.xy] = changed ? float4(finalRgb, 1.0) : float4(0, 0, 0, 0);
}
