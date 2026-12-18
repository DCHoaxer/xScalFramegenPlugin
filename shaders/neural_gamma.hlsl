// Fallout 76's TAA color is tonemapped but linear: ISGamma applies the 2.2
// gamma after TAA. DLSS 5 is given display-encoded color, so its input is
// raised to 1/2.2 here and its output back to 2.2.
Texture2D<float4> sourceColor : register(t0);
RWTexture2D<float4> targetColor : register(u0);

cbuffer GammaTransfer : register(b0)
{
    uint2 dimensions;
    float exponent;
    float unused;
};

[numthreads(8, 8, 1)]
void main(uint3 thread : SV_DispatchThreadID)
{
    if (thread.x >= dimensions.x || thread.y >= dimensions.y)
        return;
    float4 color = sourceColor.Load(int3(thread.xy, 0));
    targetColor[thread.xy] = float4(pow(saturate(color.rgb), exponent), color.a);
}
