Texture2D<float> sourceDepth : register(t0);
RWTexture2D<float> convertedDepth : register(u0);

[numthreads(8, 8, 1)]
void main(uint3 thread : SV_DispatchThreadID)
{
    uint width;
    uint height;
    sourceDepth.GetDimensions(width, height);
    if (thread.x >= width || thread.y >= height)
        return;
    convertedDepth[thread.xy] = sourceDepth.Load(int3(thread.xy, 0));
}
