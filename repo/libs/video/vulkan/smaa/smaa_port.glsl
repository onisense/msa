/* SMAA 1x (iryoku/smaa, SMAA.hlsl unchanged) as compute passes: its pixel and vertex functions called for every texel. */
layout(local_size_x = 8, local_size_y = 8) in;
layout(push_constant) uniform PC { vec4 metrics; } pc;       /* 1/w, 1/h, w, h */
#define SMAA_RT_METRICS pc.metrics
#define SMAA_PRESET_ULTRA
#define SMAA_CUSTOM_SL
#define SMAATexture2D(tex) sampler2D tex
#define SMAATexturePass2D(tex) tex
#define SMAASampleLevelZero(tex, coord) textureLod(tex, coord, 0.0)
#define SMAASampleLevelZeroPoint(tex, coord) textureLod(tex, coord, 0.0)
#define SMAASampleLevelZeroOffset(tex, coord, offset) textureLodOffset(tex, coord, 0.0, offset)
#define SMAASample(tex, coord) textureLod(tex, coord, 0.0)
#define SMAASamplePoint(tex, coord) textureLod(tex, coord, 0.0)
#define SMAASampleOffset(tex, coord, offset) textureLodOffset(tex, coord, 0.0, offset)
#define SMAA_FLATTEN
#define SMAA_BRANCH
#define lerp(a, b, t) mix(a, b, t)
#define saturate(a) clamp(a, 0.0, 1.0)
#define mad(a, b, c) (a * b + c)
#define float2 vec2
#define float3 vec3
#define float4 vec4
#define int2 ivec2
#define int3 ivec3
#define int4 ivec4
#define bool2 bvec2
#define bool3 bvec3
#define bool4 bvec4
#define discard return vec2(0.0)     /* only the edge functions do, and they give a vec2 */
#include "SMAA.hlsl"
bool outside(ivec2 p) { return any(greaterThanEqual(vec2(p), pc.metrics.zw)); }
vec2 place(ivec2 p) { return (vec2(p) + 0.5) * pc.metrics.xy; }
