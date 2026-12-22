sampler2D backdrop : register(s0);
float2 size : register(c0);
float radius : register(c1);
float strength : register(c2);
float lighting : register(c3);

float4 main(float2 uv : TEXCOORD) : COLOR
{
    float2 p = (uv - 0.5) * size;
    float2 q = abs(p) - size * 0.5 + radius;
    float2 corner = max(q, 0);
    float distance = length(corner) + min(max(q.x, q.y), 0) - radius;
    float axis = step(q.y, q.x);
    float2 normal = sign(p) * normalize(corner + float2(axis, 1 - axis) * 0.0001);
    // Small capsules must reach zero bend at their center, without folding text.
    float smallSide = min(size.x, size.y);
    float band = min(24, smallSide * 0.5);
    float amount = min(24, smallSide * 0.2);
    float edge = saturate(1 + distance / band);
    float bend = (1 - sqrt(max(0, 1 - edge * edge))) * amount * strength;
    float2 bent = saturate(uv - normal * bend / size);
    float4 color = tex2D(backdrop, bent);
    float luma = dot(color.rgb, float3(0.2126, 0.7152, 0.0722));
    color.rgb = lerp(luma.xxx, color.rgb, 1.5);
    color.rgb = lerp(color.rgb, float3(0.051, 0.047, 0.063) * color.a,
                     0.18 + 0.2 * saturate((luma - 0.5) * 2.4));
    // Remote's rim light, cheap version (ps_2_0 has a small instruction budget):
    // key light from the top left, only for the capsule (lighting = 1).
    float rim = saturate(1 + distance / 3.2);
    float lit = dot(normal, float2(-0.5, -0.866));
    float lp = max(lit, 0);
    color.rgb += rim * rim * (0.3 + 1.6 * lp * lp) * lighting * color.a;
    return color;
}
