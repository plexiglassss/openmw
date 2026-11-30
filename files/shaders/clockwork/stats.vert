#version 450

// Layers place classic units; the glyph row is in pixels.
layout(push_constant) uniform StatsParams
{
    vec4 statsLayers[2];
    vec4 statsTarget;
    vec4 statsGlyph;
    uint statsAtlas;
};

layout(location = 0) in vec4 statsRect;
layout(location = 1) in vec4 statsColour;
layout(location = 2) in uint statsCode;

layout(location = 0) out vec4 passColour;
layout(location = 1) out vec2 passTexel;
layout(location = 2) flat out uint passGlyph;
layout(location = 3) flat out vec4 passRect;

void main()
{
    const int corners[6] = int[6](0, 1, 2, 2, 1, 3);
    const int corner = corners[gl_VertexIndex];
    const vec2 along = vec2(corner & 1, corner >> 1);
    const uint code = statsCode & 0xffu;
    const uint fill = (statsCode >> 16) & 0xffu;
    const vec4 layer = statsLayers[(statsCode >> 8) & 1u];

    // Pixels from the bottom left, as the classic camera.
    vec2 lower = (statsRect.xy - layer.xy) * layer.z;
    vec2 upper = (statsRect.zw - layer.xy) * layer.z;
    passTexel = vec2(0.0);
    if (code != 0u)
    {
        // Whole pixels, so each texel lands on one.
        const vec2 pen = floor(lower + 0.5);
        lower = vec2(pen.x - statsGlyph.w, pen.y + statsGlyph.z - statsGlyph.y);
        upper = lower + statsGlyph.xy;
        const uint cell = code - 32u;
        const vec2 origin = vec2(cell % 16u, cell / 16u) * statsGlyph.xy;
        passTexel = origin + vec2(along.x, 1.0 - along.y) * statsGlyph.xy;
    }
    else if (fill >= 2u)
    {
        // Lines on an edge still reach their pixels.
        lower -= 1.0;
        upper += 1.0;
    }
    const vec2 pixel = mix(lower, upper, along);
    gl_Position = vec4(pixel.x / statsTarget.x * 2.0 - 1.0, 1.0 - pixel.y / statsTarget.y * 2.0, 0.0, 1.0);
    passColour = statsColour;
    passGlyph = statsCode;
    passRect = statsRect;
}
