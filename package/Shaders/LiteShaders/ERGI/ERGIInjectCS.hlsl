// ERGIInjectCS.hlsl: ER GI Volume static injection (src/Features/ERGIVolume.cpp, docs/ER_GI_VOLUME_DESIGN.md).
// What: one thread per texel of the 128 x 128 x 64 toroidal static volume. A texel holds the world cell
// `texel = world cell mod dims`; it is recomputed when the volume just scrolled onto it or was cleared (written
// without blend), or when its z plane is in this frame's update slice (blended 0.5 with the old value), and kept
// otherwise. The value is one bounce of every static light near the cell as L1 SH per colour channel.
// Why: point lights bounce off the walls and floors around them; the PS reads this instead of a flat ambient.
// Reference: tools/test_er_gi_rooms.py (texel_world_cell, cell_update, portal_gate, inject_point).
// LS_ERGI_SUN (static pass, exteriors): adds sunlight bounced off the ground around the cell, from the Skylighting
// zenith height map (t2) and the captured sun cascades (t3 + t98); tools/test_er_gi_math.py sun_bounce. Phase 2: the
// ground colour comes from the map ERGIGroundCS gathers off the screen (t4), the constant setting where it saw nothing.
// LS_ERGI_DYNAMIC (ERGIDynamicCS.hlsl): the 64 x 64 x 32 moving-light volume, 64-unit cells, every texel rewritten every
// frame from at most 16 moving lights (no slices, no blend: those lights move).
// Positions here are relative to the volume's min corner (world cell Origin x cell size), against float precision
// far from the world origin.

#include "Common/ColorManagement.hlsli"  // Color::PointLight / DirectionalLight: the colour space the Lighting PS lights in (ENABLE_LL)
#include "Common/FrameBuffer.hlsli"
#include "Common/SharedData.hlsli"
#include "LightLimitFix/LightLimitFix.hlsli"  // t102 / t103 local shadow cache + GetLocalShadow (the forward code)
#include "LiteShaders/ERGI/ERGIVolume.hlsli"

// ---- inputs (ERGIVolume.cpp InjectCB / GPULight / GPURoom; same layouts) ----
cbuffer InjectCB : register(b0)
{
	int4   Origin;     // xyz world cell of this frame's min corner, w frame index
	int4   OldOrigin;  // xyz last frame's min corner, w 1 = cleared (write every texel)
	float4 Params;     // x point bounce, y bounce ambient share, z cell size, w update slices
	uint4  Counts;     // x lights, y rooms, z rooms verified, w local shadow cache bound
	float4 CornerWS;   // xyz world position of the min corner (GetLocalShadow eye), w terms (1 point lights, 2 sun; debug views 2 / 3)
	float4 CornerMS;   // xyz min corner minus the eye (camera model space, zenith lookups), w sun bounce
	float4 SunAlbedo;  // rgb ground albedo (the constant setting), w unused
	int4   MapOrigin;  // xy min column of the ground colour map, z 1 = the map holds this place (ERGIGroundCS), w unused
};

struct GPULight
{
	float3 position;  // relative to the min corner
	float  radius;
	float3 color;
	float  fade;
	uint   flags;  // LightLimitFix/Common.hlsli LightFlags
	uint4  rooms;
	int    localShadowIndex;  // -1 = none
	float2 pad;
};

struct GPURoom
{
	float3 centre;  // relative to the min corner
	uint   index;   // room bit
	float3 halfExtents;
	float  pad0;
	float3 axisX;  // box axes in world space
	float  pad1;
	float3 axisY;
	float  pad2;
	float3 axisZ;
	float  pad3;
};

StructuredBuffer<GPULight> Lights : register(t0);
StructuredBuffer<GPURoom>  Rooms : register(t1);
SamplerState               LinearSampler : register(s0);

RWTexture3D<float4> VolumeR : register(u0);
RWTexture3D<float4> VolumeG : register(u1);
RWTexture3D<float4> VolumeB : register(u2);

#if defined(LS_ERGI_DYNAMIC)
static const int3 Dims = int3(64, 64, 32);
#else
static const int3 Dims = int3(128, 128, 64);
#endif
static const uint PortalStrictFlag = 1u << 0;

#if defined(LS_ERGI_SUN)
// ---- sun inputs: Skylighting zenith capture (Skylighting.cpp), sun cascades (src/ShadowCapture.cpp; the
// Common/ShadowSampling.hlsli DirectionalShadowLightData layout, declared here as ERFogInjectCS does) ----
Texture2DArray<float>  SunShadowMap : register(t3);
Texture2D<float4>      GroundMap : register(t4);  // ERGIGroundCS: rgb seen albedo x a, a seen share
SamplerComparisonState ShadowCmp : register(s1);
struct ERGIShadowData
{
	column_major float4x4 ShadowProj[2];
	column_major float4x4 InvShadowProj[2];
	float2 EndSplitDistances;
	float2 StartSplitDistances;
};
StructuredBuffer<ERGIShadowData> SunShadowLights : register(t98);

#	include "LiteShaders/ERGI/ERGIGround.hlsli"  // GroundHeight (zenith t2), shared with the ground colour gather

// tools/test_er_gi_math.py ground_albedo: the seen colour of the ground under a_xyMS, the constant for the unseen share
// (and outside the map, whose texel there holds another column)
float3 GroundAlbedoAt(float2 a_xyMS)
{
	const int2 column = Origin.xy + int2(floor((a_xyMS - CornerMS.xy) / Params.z));
	[branch] if (!LsERGIGround::Inside(column, MapOrigin.xyz))
		return SunAlbedo.rgb;
	const float4 g = GroundMap.Load(int3(LsERGIGround::Texel(column), 0));
	return g.rgb + SunAlbedo.rgb * (1.0 - g.a);
}

// Sun visibility at a world position: the first cascade that covers it (1 outside both).
float SunVisibility(float3 a_positionWS)
{
	const ERGIShadowData sd = SunShadowLights[0];
	const float3         ls0 = mul(sd.ShadowProj[0], float4(a_positionWS, 1.0)).xyz;
	const float3         ls1 = mul(sd.ShadowProj[1], float4(a_positionWS, 1.0)).xyz;
	const bool           in0 = all(ls0.xy > 0.0) && all(ls0.xy < 1.0);
	const bool           in1 = all(ls1.xy > 0.0) && all(ls1.xy < 1.0);
	float                vis = 1.0;
	[branch] if (in0 || in1)
	{
		const float3 ls = in0 ? ls0 : ls1;
		vis = SunShadowMap.SampleCmpLevelZero(ShadowCmp, float3(ls.xy, in0 ? 0.0 : 1.0), ls.z - 0.0005);
	}
	return vis;
}

// tools/test_er_gi_math.py sun_bounce (0.32.8): the ground is a lit lower hemisphere. Its radiance is the weighted
// mean of 8 Vogel disk samples (radius 3 cells, rotated per world cell; weight 1 / (1 + d^2 / R^2)), its axis the
// weighted mean ground normal; a sample above the cell counts as unlit, one outside the height map is left out.
// SH of a uniform hemisphere of radiance L below axis a: L1 = L Y1 pi (-a), L0 = L Y0 2 pi: a flat lit ground of
// exitance E gives E to a down-facing surface, E / 2 to a wall, 0 to an up-facing one. Before 0.32.8 the samples were
// summed without their solid angle: 15-35x too dark (1-3% of the scene in game, clear noon).
void AddSunBounce(float3 a_p, int3 a_w, inout float4 a_shR, inout float4 a_shG, inout float4 a_shB)
{
	const float3 L = SharedData::DirLightDirection.xyz;  // toward the sun
	if (L.z <= 0.0)
		return;
	const float  cell = Params.z;
	const float  R = 3.0 * cell;
	const float3 cellMS = a_p + CornerMS.xyz;
	const uint   hash = ((uint)a_w.x * 73856093u) ^ ((uint)a_w.y * 19349663u) ^ ((uint)a_w.z * 83492791u);
	const float  angle = (hash & 0xffffu) * (6.2831853 / 65536.0);
	const float3 light = Color::DirectionalLight(SharedData::DirLightColor.xyz) * (CornerMS.w / 3.14159265);
	float  wsum = 0.0;
	float3 radiance = 0.0;
	float3 axis = 0.0;
	[loop] for (uint i = 0; i < 8; i++)
	{
		const float r = sqrt((i + 0.5) / 8.0);
		const float a = i * 2.39996323 + angle;
		const float2 xy = cellMS.xy + float2(cos(a), sin(a)) * (r * R);
		float h, hx0, hx1, hy0, hy1;
		if (!LsERGIGround::GroundHeight(xy, h) ||
			!LsERGIGround::GroundHeight(xy - float2(cell, 0.0), hx0) || !LsERGIGround::GroundHeight(xy + float2(cell, 0.0), hx1) ||
			!LsERGIGround::GroundHeight(xy - float2(0.0, cell), hy0) || !LsERGIGround::GroundHeight(xy + float2(0.0, cell), hy1))
			continue;
		const float3 g = float3(xy, h);
		const float3 d = g - cellMS;
		const float  w = 1.0 / (1.0 + dot(d, d) / (R * R));
		wsum += w;
		if (h >= cellMS.z)
			continue;  // ground above the cell: unlit for it
		const float3 n = normalize(float3(-(hx1 - hx0) / (2.0 * cell), -(hy1 - hy0) / (2.0 * cell), 1.0));
		axis += n * w;
		const float ndl = dot(n, L);
		if (ndl <= 0.0)
			continue;
		radiance += light * GroundAlbedoAt(xy) * (SunVisibility(g - CornerMS.xyz + CornerWS.xyz) * ndl * w);
	}
	const float la = length(axis);
	if (wsum <= 0.0 || la <= 0.0)
		return;
	radiance /= wsum;
	const float4 basis = float4(-axis / la * (LsERGI::Y1 * 3.14159265), LsERGI::Y0 * 2.0 * 3.14159265);
	a_shR += basis * radiance.r;
	a_shG += basis * radiance.g;
	a_shB += basis * radiance.b;
}
#endif

// Room bits of the boxes containing p (tools/test_er_gi_rooms.py obb_contains).
uint4 RoomMask(float3 p)
{
	uint4 mask = 0;
	[loop] for (uint i = 0; i < Counts.y; i++)
	{
		const GPURoom r = Rooms[i];
		const float3  d = p - r.centre;
		const float3  local = float3(dot(d, r.axisX), dot(d, r.axisY), dot(d, r.axisZ));
		if (all(abs(local) <= r.halfExtents))
			mask |= (uint4(0, 1, 2, 3) == (r.index >> 5)) ? (1u << (r.index & 31)) : 0u;
	}
	return mask;
}

[numthreads(4, 4, 4)] void main(uint3 tid : SV_DispatchThreadID)
{
	if (any(tid >= uint3(Dims)))
		return;

	// texel -> world cell (texel_world_cell), then the update rule (cell_update)
	const int3 t = int3(tid);
	// positive modulo in uint (|Origin| stays far below 4096 volumes = 16M units)
	const int3 w = Origin.xyz + int3(uint3(t - Origin.xyz + Dims * 4096) % uint3(Dims));
#if defined(LS_ERGI_DYNAMIC)
	const bool write = true;
#else
	const bool write = OldOrigin.w != 0 || any(w < OldOrigin.xyz) || any(w >= OldOrigin.xyz + Dims);
#endif
	const uint slices = max((uint)Params.w, 1u);
	if (!write && (tid.z % slices) != ((uint)Origin.w % slices))
		return;

	const float3 p = (float3(w - Origin.xyz) + 0.5) * Params.z;
	float4       shR = 0.0, shG = 0.0, shB = 0.0;
	uint4        mask = 0;
	bool         maskDone = false;

	const uint terms = (uint)CornerWS.w;
	const uint lightCount = (terms & 1u) ? Counts.x : 0u;
	[loop] for (uint i = 0; i < lightCount; i++)
	{
		const GPULight light = Lights[i];
		const float3   toLight = light.position - p;
		const float    dist = length(toLight);
		if (dist >= light.radius)
			continue;
		// portal_gate: portal-strict lights only inside their own rooms, never while the boxes are unverified
		[branch] if (light.flags & PortalStrictFlag)
		{
			if (!Counts.z)
				continue;
			if (!maskDone) {
				mask = RoomMask(p);
				maskDone = true;
			}
			if (!any(mask & light.rooms))
				continue;
		}
		const float3 n = dist > 1e-4 ? toLight / dist : float3(0.0, 0.0, 1.0);
		float        v = Params.x * light.fade * LsERGI::PointFalloff(dist, light.radius);
		// the LLF cache shadows the light from this cell (the cell centre stands in for the bouncing surfaces)
		[branch] if (Counts.w && light.localShadowIndex >= 0)
			v *= LightLimitFix::GetLocalShadow(LinearSampler, (uint)light.localShadowIndex, p, CornerWS.xyz, n, false, 0.0);
		// inject_point: L1 toward the light, its directional part scaled by (1 - ambient share)
		float4 basis = LsERGI::ProjectL1(n, v);
		basis.xyz *= 1.0 - Params.y;
		const float3 color = Color::PointLight(light.color);  // as the Lighting PS lights with it (LLF buffer holds the raw colour)
		shR += basis * color.r;
		shG += basis * color.g;
		shB += basis * color.b;
	}
#if defined(LS_ERGI_SUN)
	[branch] if (terms & 2u)
		AddSunBounce(p, w, shR, shG, shB);
#endif

	if (!write) {  // re-updated texel: temporal 0.5 against flicker as lights fade in and out of the list
		shR = lerp(VolumeR[tid], shR, 0.5);
		shG = lerp(VolumeG[tid], shG, 0.5);
		shB = lerp(VolumeB[tid], shB, 0.5);
	}
	VolumeR[tid] = shR;
	VolumeG[tid] = shG;
	VolumeB[tid] = shB;
}
