/*
 * The march of one volume effect (src/scene/volume_effect.c) at the march's
 * resolution, inside the explosion's scissor: scene_volume_march.hlsli along
 * this pixel's ray. Only for an explosion marched coarse
 * (scene_volume_march.comp), on the march pixels where the scene's depth
 * changes within a coarse pixel, which g_occlusion marks. The output has
 * premultiplied alpha and is blended under what is drawn.
 */
Texture3D<float2> g_density_temp : register(t0, space2);
Texture3D<float> g_flames : register(t1, space2);
Texture3D<float4> g_index : register(t2, space2);
Texture3D<float4> g_flame_index : register(t3, space2);
Texture3D<float4> g_light : register(t4, space2);
Texture2D<float4> g_tables : register(t5, space2);
Texture2D<float4> g_light_lut : register(t6, space2);
Texture3D<float> g_density_fine : register(t7, space2);
/* the scene's nearest depth over the render pixels of each march pixel
 * (reverse-Z: 1 at the near plane, 0 for the sky; scene_volume_coarse_depth),
 * or of each coarse march pixel; read with Load */
Texture2D<float> g_depth : register(t8, space2);
/* the fog volume, storage texture 0, after the nine sampled textures
 * (AeronSceneFogVolume_Bind) */
Texture3D<float4> g_fog_volume : register(t9, space2);
/* storage texture 1: the coarse march's edge marks
 * (scene_volume_upsample.frag), alpha 0 where the explosion is marched here;
 * its opacity is what hides the pixel, read with Load when occlusion.x is 1 */
Texture2D<float4> g_occlusion : register(t10, space2);
SamplerState g_density_temp_sampler : register(s0, space2);
SamplerState g_flames_sampler : register(s1, space2);
SamplerState g_index_sampler : register(s2, space2);
SamplerState g_flame_index_sampler : register(s3, space2);
SamplerState g_light_sampler : register(s4, space2);
SamplerState g_tables_sampler : register(s5, space2);
SamplerState g_lut_sampler : register(s6, space2);
SamplerState g_density_fine_sampler : register(s7, space2);
SamplerState g_depth_sampler : register(s8, space2);

#define VM_INDEX(uvw, lod) g_index.SampleLevel(g_index_sampler, uvw, lod)
#define VM_FLAME_INDEX(uvw, lod) g_flame_index.SampleLevel(g_flame_index_sampler, uvw, lod)
#define VM_DENSITY_FINE(uvw, lod) g_density_fine.SampleLevel(g_density_fine_sampler, uvw, lod)
#define VM_DENSITY_TEMP(uvw, lod) g_density_temp.SampleLevel(g_density_temp_sampler, uvw, lod)
#define VM_FLAMES(uvw, lod) g_flames.SampleLevel(g_flames_sampler, uvw, lod)
#define VM_FOG_FADE(world_position) scene_fog_effect_transmittance(g_fog_volume, march_params.fog, world_position)
#include "scene_volume_march_params.hlsli"

cbuffer March : register(b0, space3)
{
	VolumeMarchParams march_params;
};

#define VM_U march_params
#include "scene_volume_march.hlsli"

struct MarchOut
{
	float4 color : SV_Target0;
	float4 layer : SV_Target1;
};

MarchOut main(float4 position : SV_Position)
{
	/* What g_occlusion lets through: nothing on the pixels the scaled-up
	 * coarse image already has, everything on its edges. */
	float in_front = 1.0;
	if (march_params.occlusion.x > 0.5) {
		in_front = 1.0 - g_occlusion.Load(int3((int2)position.xy, 0)).a;
		if (in_front < march_params.occlusion.y)
			discard;
	}
	MarchOut o;
	if (!volume_march(position.xy, in_front, o.color, o.layer))
		discard;
	return o;
}
