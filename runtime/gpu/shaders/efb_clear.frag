#version 460
// The clear colour (BP 0x4F / 0x50); the pipeline's write mask keeps the channels the clear must not touch.
layout(push_constant) uniform Clear { vec4 color; } pc;
layout(location = 0) out vec4 out_color;
void main() { out_color = pc.color; }
