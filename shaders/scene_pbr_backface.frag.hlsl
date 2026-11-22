/*
 * Back-face fill fragment shader for the glTF (PBR) mesh path.
 *
 * Paired with scene_pbr_backface.vert. Drawn after the opaque meshes with
 * their visible faces culled instead of their back faces, and a strict,
 * biased depth test, so a fragment survives only
 * where no front face covers it: through hairline cracks between authored
 * surfaces and into open shells. There it shows a dark interior instead of
 * the background behind the model.
 *
 * The interior is fogged like the mesh around it. The shader reads what
 * the opaque meshes' draws bound in the same pass: the scene lighting block
 * at slot 2, the specular cube at slot 8 and the fog volume, storage
 * texture 0. It declares no storage buffers, so on Metal its buffer indices
 * are the uniform slots.
 */

#define AERON_SCENE_LIGHTING_ENVIRONMENT 1
#define AERON_CLUSTER_NO_FRAGMENT_BUFFERS 1
#include "scene_clustered_lights.hlsli"

TextureCube<float4> g_specular_environment : register(t8, space2);
SamplerState g_specular_environment_sampler : register(s8, space2);
/* The fog volume, storage texture 0: after the nine sampled textures. */
Texture3D<float4> g_fog_volume : register(t9, space2);

float4 main(float4 position : SV_Position, float3 world_pos : TEXCOORD0) : SV_Target0
{
	float3 color = float3(0.004f, 0.004f, 0.0045f);
	if (fs_fog.params.x > 0.0f) {
		float3 to_surface = world_pos - fs_cluster_camera_position;
		float  distance   = length(to_surface);
		float  past       = scene_fog_distance_past_volume(fs_fog, to_surface, distance);
		float3 fog_color  = float3(0.0f, 0.0f, 0.0f);
		[branch] if (past > 0.0f) {
			float3 direction = to_surface / max(distance, 1.0e-6f);
			float3 sky       = float3(0.0f, 0.0f, 0.0f);
			[branch] if (fs_fog.params.z > 0.0f) {
				float3 local = float3(dot(direction, fs_environment_basis[0].xyz),
									  dot(direction, fs_environment_basis[1].xyz),
									  dot(direction, fs_environment_basis[2].xyz));
				sky = max(g_specular_environment.SampleLevel(g_specular_environment_sampler, normalize(local),
															 fs_fog.params.w).rgb,
						  0.0f);
			}
			fog_color = scene_fog_color(fs_fog, direction, sky);
		}
		color = scene_fog_apply_point(g_fog_volume, fs_fog, color, to_surface, past, fog_color);
	}
	return float4(color, 1.0f);
}
