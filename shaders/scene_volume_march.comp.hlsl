/*
 * The march of the explosions (src/scene/volume_effect.c), into the march's image, or for the explosions close to the
 * camera into the coarse march's: each thread is a pixel, and marches the explosions whose rectangles touch its 8 x 8
 * tile, the nearest first (scene_volume_march.hlsli), each
 * under the ones before. A ray stops where what is in front, times what its own smoke lets through, falls under the
 * cut, so an explosion behind another's smoke costs only what shows of it, with no passes or copies between them.
 *
 * One dispatch per run of explosions of the same asset, in draw order (usually one): its textures, tables and colour
 * treatment are bound for the dispatch, which takes only its explosions' bits of the tiles' masks. The march's image
 * and the explosion layer are read first, where the coarse march or the runs before left them (or start empty), and
 * written once at the end.
 *
 * An explosion's level is in the streaming pool (the finest levels, set 0) or in its asset's textures (set 1,
 * occlusion.z): both sets are bound.
 *
 * The march's work, for the automatic quality (AeronScene_SetVolumeEffectQuality): the first pixel of each tile adds
 * the steps its rays used, times run.z, to g_work's first word, a running total, and the first tile of each dispatch
 * stores the frame's number (run.w) in its second. One pixel in 64 is enough for the frame's total, and an atomic add
 * per pixel or per explosion cost several times more.
 */
#define VOLUME_TREATMENT_SPACE space2
/* the steps the last volume_march used (scene_volume_march.hlsli) */
#define VM_WORK
static uint g_vm_work;

/* set 0: the streaming pool */
Texture3D<float> g_density_fine : register(t0, space0);
Texture3D<float2> g_density_temp_pool : register(t1, space0);
Texture3D<float> g_flames_pool : register(t2, space0);
Texture3D<float4> g_index_pool : register(t3, space0);
Texture3D<float4> g_flame_index_pool : register(t4, space0);
/* set 1: the asset's textures */
Texture3D<float2> g_density_temp_asset : register(t5, space0);
Texture3D<float> g_flames_asset : register(t6, space0);
Texture3D<float4> g_index_asset : register(t7, space0);
Texture3D<float4> g_flame_index_asset : register(t8, space0);
/* the light grids, the asset's tables */
Texture3D<float4> g_light : register(t9, space0);
Texture2D<float4> g_tables : register(t10, space0);
Texture2D<float4> g_light_lut : register(t11, space0);
SamplerState g_density_fine_sampler : register(s0, space0);
SamplerState g_density_temp_pool_sampler : register(s1, space0);
SamplerState g_flames_pool_sampler : register(s2, space0);
SamplerState g_index_pool_sampler : register(s3, space0);
SamplerState g_flame_index_pool_sampler : register(s4, space0);
SamplerState g_density_temp_asset_sampler : register(s5, space0);
SamplerState g_flames_asset_sampler : register(s6, space0);
SamplerState g_index_asset_sampler : register(s7, space0);
SamplerState g_flame_index_asset_sampler : register(s8, space0);
SamplerState g_light_sampler : register(s9, space0);
SamplerState g_tables_sampler : register(s10, space0);
SamplerState g_lut_sampler : register(s11, space0);
/* the scene's nearest depth per pixel of the image, storage texture 0, read with Load */
Texture2D<float> g_depth : register(t12, space0);
/* the fog volume, storage texture 1 (AeronSceneFogVolume_Texture) */
Texture3D<float4> g_fog_volume : register(t13, space0);

#define VM_ASSET (VM_U.occlusion.z > 0.5)
#define VM_INDEX(uvw, lod) \
	(VM_ASSET ? g_index_asset.SampleLevel(g_index_asset_sampler, uvw, lod) : g_index_pool.SampleLevel(g_index_pool_sampler, uvw, lod))
#define VM_FLAME_INDEX(uvw, lod)                                                         \
	(VM_ASSET ? g_flame_index_asset.SampleLevel(g_flame_index_asset_sampler, uvw, lod) \
	          : g_flame_index_pool.SampleLevel(g_flame_index_pool_sampler, uvw, lod))
#define VM_DENSITY_FINE(uvw, lod) g_density_fine.SampleLevel(g_density_fine_sampler, uvw, lod)
#define VM_DENSITY_TEMP(uvw, lod)                                                          \
	(VM_ASSET ? g_density_temp_asset.SampleLevel(g_density_temp_asset_sampler, uvw, lod) \
	          : g_density_temp_pool.SampleLevel(g_density_temp_pool_sampler, uvw, lod))
#define VM_FLAMES(uvw, lod) \
	(VM_ASSET ? g_flames_asset.SampleLevel(g_flames_asset_sampler, uvw, lod) : g_flames_pool.SampleLevel(g_flames_pool_sampler, uvw, lod))
#define VM_FOG_FADE(world_position) scene_fog_effect_transmittance(g_fog_volume, VM_U.fog, world_position)
#include "scene_volume_march_params.hlsli"

/* the explosions, in draw order (the nearest first), and per tile the explosions whose rectangles touch it, one bit
 * each, the coarse image's tiles first (storage buffers 0 and 1) */
StructuredBuffer<VolumeMarchParams> g_params : register(t14, space0);
StructuredBuffer<uint2> g_masks : register(t15, space0);

/* the explosion being marched */
static uint g_current;
#define VM_U g_params[g_current]
#include "scene_volume_march.hlsli"
RWTexture2D<float4> g_march : register(u0, space1);
RWTexture2D<float4> g_layer : register(u1, space1);
RWByteAddressBuffer g_work : register(u2, space1);

cbuffer Dispatch : register(b0, space2)
{
	/* xy the first tile, z the tiles across in g_masks, w 1 to start from the image and layer (the coarse march's) */
	uint4 tiles;
	/* xy the image's size in pixels, z its first tile in g_masks */
	uint4 size;
	/* x the share of the pixel under which a ray stops (OCCLUSION_CUT) */
	float4 settings;
	/* xy this dispatch's explosions' bits in the masks, z the work's weight (the square of a march pixel's width in
	 * render pixels), w the frame's number */
	uint4 run;
};

[numthreads(8, 8, 1)] void main(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID)
{
	uint2 tile = group.xy + tiles.xy;
	uint2 pixel = tile * 8u + thread.xy;
	if (pixel.x >= size.x || pixel.y >= size.y)
		return;
	uint2 mask = g_masks[size.z + tile.y * tiles.z + tile.x] & run.xy;
	float4 color = 0.0, layer = 0.0;
	if (tiles.w != 0u) {
		color = g_march[pixel];
		layer = g_layer[pixel];
	}
	float2 position = float2(pixel) + 0.5;
	uint work = 0u;
	[loop] for (uint word = 0u; word < 2u; ++word) {
		uint bits = word == 0u ? mask.x : mask.y;
		[loop] while (bits != 0u && 1.0 - color.a >= settings.x) {
			uint i = firstbitlow(bits) + word * 32u;
			bits &= bits - 1u;
			float in_front = 1.0 - color.a;
			float4 c, l;
			g_current = i;
			g_vm_work = 0u;
			if (volume_march(position, in_front, c, l)) {
				/* under what is in front: premultiplied colour and opacity; the layer's start and end with MAX */
				color += in_front * c;
				layer.rgb = max(layer.rgb, l.rgb);
				layer.a += (1.0 - layer.a) * l.a;
			}
			work += g_vm_work;
		}
	}
	g_march[pixel] = color;
	g_layer[pixel] = layer;
	/* the tile's first pixel, which is always in the image, so it never returns early; found from `pixel`, which
	 * the writes above keep anyway: keeping the group's index through the march as well cost 5% */
	if (((pixel.x | pixel.y) & 7u) == 0u) {
		g_work.InterlockedAdd(0u, work * run.z);
		if (pixel.x == tiles.x * 8u && pixel.y == tiles.y * 8u)
			g_work.Store(4u, run.w);
	}
}
