#include <metal_stdlib>
using namespace metal;

kernel void readSurface(texture2d<float, access::read> image [[texture(0)]],
                        device uint *rows [[buffer(0)]], uint y [[thread_position_in_grid]]) {
    uint hash = 2166136261u;
    for (uint x = 0; x < image.get_width(); ++x) {
        uint4 p = uint4(round(image.read(uint2(x, y)) * 255.0f));
        uint bgra = p.b | (p.g << 8) | (p.r << 16) | (p.a << 24);
        hash = (hash ^ bgra) * 16777619u;
    }
    rows[y] = hash;
}
