#version 450

// Match ImGui's Vulkan backend. UNORM SDR targets use its stock shader.
layout(set = 0, binding = 0) uniform texture2D atlas;
layout(set = 1, binding = 0) uniform sampler atlasSampler;
layout(location = 0) in struct { vec4 color; vec2 uv; } vertex;
layout(location = 0) out vec4 result;

void main()
{
	vec4 ui = vertex.color * texture(sampler2D(atlas, atlasSampler), vertex.uv);
	vec3 rgb = mix(ui.rgb / 12.92, pow((ui.rgb + 0.055) / 1.055, vec3(2.4)), step(0.04045, ui.rgb));
	const float paperWhite = 203.0;
#if defined(MENU_HDR10)
	// Rec.709 to Rec.2020 (column-major), then ST 2084.
	const mat3 to2020 = mat3(
		0.627404, 0.069097, 0.016391,
		0.329283, 0.919540, 0.088013,
		0.043313, 0.011363, 0.895596);
	vec3 p = pow((to2020 * rgb) * (paperWhite / 10000.0), vec3(2610.0 / 16384.0));
	rgb = pow((3424.0 + 2413.0 * 32.0 * p) / (4096.0 + 2392.0 * 32.0 * p), vec3(2523.0 / 32.0));
#elif defined(MENU_SCRGB)
	rgb *= paperWhite / 80.0;
#endif
	// An sRGB attachment encodes linear RGB on write.
	result = vec4(rgb, ui.a);
}
