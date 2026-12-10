// SPDX-License-Identifier: GPL-3.0-or-later

// metaltri's shaders: a triangle whose corners and colour come from the shader itself or from
// buffers, and a compute kernel from one buffer into another. And metalfetch's.
#include <metal_stdlib>
using namespace metal;

struct Vertex {
  float4 position [[position]];
};

struct Uniforms {
  float4 colour;
};

// The lower left half of clip space.
constant float2 kCorners[3] = {float2(-1, -1), float2(1, -1), float2(-1, 1)};

vertex Vertex tri_vertex_own(uint id [[vertex_id]]) {
  Vertex out;
  out.position = float4(kCorners[id], 0.0, 1.0);
  return out;
}

vertex Vertex tri_vertex_buffer(uint id [[vertex_id]], const device float2* positions [[buffer(0)]]) {
  Vertex out;
  out.position = float4(positions[id], 0.0, 1.0);
  return out;
}

fragment float4 tri_fragment_own(Vertex in [[stage_in]]) {
  return float4(1.0, 0.5, 0.25, 1.0);
}

fragment float4 tri_fragment_buffer(Vertex in [[stage_in]], constant Uniforms& uniforms [[buffer(0)]]) {
  return uniforms.colour;
}

// metalfetch's: the whole target, in a colour from a buffer, and what the target holds at the
// pixel with its red raised by a quarter: a read of the attachment being drawn into.
constant float2 kWhole[3] = {float2(-1, -1), float2(3, -1), float2(-1, 3)};

vertex Vertex whole_vertex(uint id [[vertex_id]]) {
  Vertex out;
  out.position = float4(kWhole[id], 0.0, 1.0);
  return out;
}

fragment float4 fetch_fragment(Vertex in [[stage_in]], float4 was [[color(0)]]) {
  return float4(was.r + 0.25, was.g, was.b, 1.0);
}

// metalfetch's three attachments, as Core Animation's passes have them: the one that is stored
// and two of its own formats the pass neither loads nor stores (Memoryless on a device that
// keeps them in the tile). `seed_three` writes all three from a buffer, `carry_three` reads all
// three and writes all three: a chain of reads of what the draws before it left.
struct Three {
  half4 c0 [[color(0)]];
  half4 c1 [[color(1)]];
  float c2 [[color(2)]];
};

fragment Three seed_three(Vertex in [[stage_in]], constant Uniforms& uniforms [[buffer(0)]]) {
  Three out;
  out.c0 = half4(0.0h, 0.0h, 0.0h, 1.0h);
  out.c1 = half4(uniforms.colour);
  out.c2 = uniforms.colour.w;
  return out;
}

fragment Three carry_three(Vertex in [[stage_in]], Three was) {
  Three out;
  out.c1 = half4(was.c1.r + 0.125h, was.c1.g, was.c1.b, 1.0h);
  out.c2 = was.c2 + 0.25;
  out.c0 = half4(out.c1.r, out.c1.g, half(out.c2), 1.0h);
  return out;
}

// metalfetch's SHORT mode: the function reads and writes all three colours, as Core Animation's
// do, in a pass that attaches only the first two. Metal leaves the third's read undefined; this
// one keeps it out of what it writes, as a shader that reads a colour its pass does not attach
// must, and adds a thousandth of it so the read is not optimised away.
// metalfetch's OVERLAP mode: the same triangle twice in one draw, so its fragments overlap at
// every pixel. Metal runs them in primitive order, each reading what the one before wrote.
vertex Vertex whole_vertex_twice(uint id [[vertex_id]]) {
  Vertex out;
  out.position = float4(kWhole[id % 3], 0.0, 1.0);
  return out;
}

fragment Three carry_three_short(Vertex in [[stage_in]], Three was) {
  Three out;
  out.c1 = half4(was.c1.r + 0.125h, was.c1.g, was.c1.b, 1.0h);
  out.c2 = was.c2 + 0.25;
  out.c0 = half4(out.c1.r, out.c1.g, half(out.c2), 1.0h);
  return out;
}

// metalfetch's READ0 mode: `carry_three`, reading colour 0 as well and raising its red by a 64th,
// so colour 0 carries what every earlier draw of the pass and every earlier pass left.
fragment Three carry_three_read0(Vertex in [[stage_in]], Three was) {
  Three out;
  out.c1 = half4(was.c1.r + 0.125h, was.c1.g, was.c1.b, 1.0h);
  out.c2 = was.c2 + 0.25;
  out.c0 = half4(was.c0.r + 0.015625h, out.c1.r, half(out.c2), 1.0h);
  return out;
}

// metalfetch's TILES mode: the target in tiles of `tiles.x` by `tiles.y`, each two triangles that
// cover it once, and all of them again and again, so one draw covers each pixel with as many small
// triangles as it repeats them, far apart in the draw, as a mesh's overlapping triangles do.
vertex Vertex tiles_vertex(uint id [[vertex_id]], constant uint2& tiles [[buffer(1)]]) {
  const uint triangle = id / 3, corner = id % 3;
  const uint tile = (triangle / 2) % (tiles.x * tiles.y);
  const float2 corners[6] = {float2(0, 0), float2(1, 0), float2(0, 1), float2(1, 0), float2(1, 1), float2(0, 1)};
  const float2 at = (float2(tile % tiles.x, tile / tiles.x) + corners[(triangle % 2) * 3 + corner]) / float2(tiles);
  Vertex out;
  out.position = float4(at.x * 2 - 1, 1 - at.y * 2, 0.0, 1.0);
  return out;
}

kernel void triple_plus_one(const device uint* in [[buffer(0)]], device uint* out [[buffer(1)]],
                            uint id [[thread_position_in_grid]]) {
  out[id] = in[id] * 3 + 1;
}
