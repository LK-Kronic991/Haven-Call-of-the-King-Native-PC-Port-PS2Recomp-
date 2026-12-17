// GS block/pixel swizzle tables, one SSBO (filled by the C++ side from haven_gs_tables.h).
// Per layout class L: block table at L*32, pixel table at kHavenPixOff[L].
layout(std430, binding = 7) readonly buffer HTables { uint swz[]; };
const uint kHavenPixOff[8] = uint[](256u, 320u, 384u, 512u, 640u, 768u, 896u, 1152u);
