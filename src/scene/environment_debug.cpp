/*
 * Environment debug window: the prepared environments, the active one, and
 * live edits of their intensity, strengths, ambient fill, rotation, lights
 * and fog. Built only with AERON_DEBUG_UI. The overlay is built in
 * Aeron_Present, after the game recorded its frame, so edits apply between
 * frames.
 */

#include "environment_internal.h"

#include "aeron/debug.h"
#include "aeron/scene/scene3d.h"

#include <imgui.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace {

AeronEnvironmentLibrary* g_library;
AeronEnvironmentDebugRowsFn g_rows;
void* g_rows_user;
bool g_registered;

const EnvTexture* find_texture(const AeronEnvironmentLibrary* library, const char* path) {
	for (uint32_t i = 0; i < library->texture_count; ++i)
		if (strcmp(library->textures[i].path, path) == 0)
			return &library->textures[i];
	return nullptr;
}

void texture_row(const AeronEnvironmentLibrary* library, const char* label, const char* path) {
	if (!path[0])
		return;
	const EnvTexture* e = find_texture(library, path);
	if (e && e->texture)
		ImGui::Text("%s: %s (%d px, %d levels, %.1f MiB)", label, path, e->size, e->level_count,
					(double)e->bytes / (1024.0 * 1024.0));
	else
		ImGui::Text("%s: %s (%s)", label, path, e && e->failure[0] ? e->failure : "not loaded");
}

void copy_yaml(const EnvSlot* slot) {
	AeronEnvironmentDefinition* d =
		static_cast<AeronEnvironmentDefinition*>(malloc(sizeof(AeronEnvironmentDefinition)));
	if (!d)
		return;
	*d = slot->prepared.settings;
	/* A rotation that came from the reference belongs in the game's mapping. */
	if (slot->reference.has_rotation)
		memcpy(d->rotation_degrees, slot->prepared.definition->rotation_degrees, sizeof d->rotation_degrees);
	const size_t length = AeronEnvironment_FormatDefinitionYaml(d, nullptr, 0);
	char* text = static_cast<char*>(malloc(length + 256));
	if (text) {
		AeronEnvironment_FormatDefinitionYaml(d, text, length + 1);
		if (slot->reference.has_rotation) {
			const float* r = slot->prepared.settings.rotation_degrees;
			snprintf(text + length, 256,
					 "# reference\nenvironment: %s\nrotation_degrees: [%.9g, %.9g, %.9g]\n",
					 slot->reference.environment, (double)r[0], (double)r[1], (double)r[2]);
		}
		ImGui::SetClipboardText(text);
		free(text);
	}
	free(d);
}

float linear_to_srgb(float value) {
	return value <= 0.0031308f ? value * 12.92f : 1.055f * powf(value, 1.0f / 2.4f) - 0.055f;
}

float srgb_to_linear(float value) {
	return value <= 0.04045f ? value / 12.92f : powf((value + 0.055f) / 1.055f, 2.4f);
}

float peak_of(const float color[3]) { return fmaxf(color[0], fmaxf(color[1], color[2])); }

/* Edits a linear color that `intensity` multiplies. The fields hold the linear
 * values, as in the file. ImGui's colors are sRGB values, so the swatch and
 * the picker get the color in sRGB. They then look like the result, and the
 * hex code is the same as in a paint program, but the picker's RGB values
 * aren't the ones in the file. The picker can't show channels above 1, so it
 * moves what is above 1 into `intensity`. */
bool color_editor(const char* label, float color[3], float* intensity, float max_intensity) {
	const float scale = fmaxf(peak_of(color), 1.0f);
	const float spacing = ImGui::GetStyle().ItemInnerSpacing.x;
	ImGui::PushID(label);
	ImGui::SetNextItemWidth(ImGui::CalcItemWidth() - ImGui::GetFrameHeight() - spacing);
	bool changed =
		ImGui::DragFloat3("##values", color, 0.005f, 0.0f, scale, "%.3f", ImGuiSliderFlags_AlwaysClamp);
	float shown[3];
	for (int c = 0; c < 3; ++c)
		shown[c] = linear_to_srgb(color[c] / scale);
	ImGui::SameLine(0.0f, spacing);
	if (ImGui::ColorButton("##swatch", ImVec4(shown[0], shown[1], shown[2], 1.0f),
						   ImGuiColorEditFlags_NoTooltip))
		ImGui::OpenPopup("picker");
	ImGui::SameLine(0.0f, spacing);
	ImGui::TextUnformatted(label);
	if (ImGui::BeginPopup("picker")) {
		ImGui::SetNextItemWidth(ImGui::GetFrameHeight() * 12.0f);
		if (ImGui::ColorPicker3("##picker", shown, ImGuiColorEditFlags_Float)) {
			for (int c = 0; c < 3; ++c)
				color[c] = srgb_to_linear(fminf(fmaxf(shown[c], 0.0f), 1.0f));
			*intensity = fminf(*intensity * scale, max_intensity);
			changed = true;
		}
		ImGui::EndPopup();
	}
	ImGui::PopID();
	return changed;
}

/* The ambient fill is a single radiance in the file, so its brightest channel
 * is the brightness, and the picker only changes the hue and the saturation. */
bool ambient_fill_editor(float fill[3]) {
	/* The window keeps the color, because a fill of 0 has none. */
	ImGuiStorage* storage = ImGui::GetStateStorage();
	const ImGuiID ids[3] = { ImGui::GetID("fill_r"), ImGui::GetID("fill_g"), ImGui::GetID("fill_b") };
	float brightness = peak_of(fill);
	float color[3];
	for (int c = 0; c < 3; ++c)
		color[c] = brightness > 0.0f ? fill[c] / brightness : storage->GetFloat(ids[c], 1.0f);
	bool changed = color_editor("Ambient fill", color, &brightness, AERON_ENV_MAX_RADIANCE);
	changed |=
		ImGui::SliderFloat("Ambient intensity", &brightness, 0.0f, AERON_ENV_MAX_RADIANCE, "%.3f W/m^2/sr",
						   ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_AlwaysClamp);
	ImGui::SetItemTooltip("How bright the ambient fill's color is.");
	const float peak = peak_of(color);
	if (!changed || !(peak > 0.0f))
		return false;
	for (int c = 0; c < 3; ++c) {
		storage->SetFloat(ids[c], color[c] / peak);
		fill[c] = color[c] / peak * brightness;
	}
	return true;
}

bool light_editor(EnvSlot* slot, uint32_t index) {
	AeronEnvironmentDefinition* s = &slot->prepared.settings;
	AeronEnvironmentLightDefinition* d = &s->lights[index];
	const AeronEnvironmentLight* l = &slot->prepared.lights[index];
	bool changed = false;
	ImGui::PushID(static_cast<int>(index));
	if (ImGui::TreeNodeEx("light", ImGuiTreeNodeFlags_DefaultOpen, "%s%s", d->name,
						  d->primary ? " (primary)" : "")) {
		changed |= ImGui::DragFloat3("Direction", d->direction_cube, 0.005f, -1.0f, 1.0f, "%.3f");
		ImGui::SetItemTooltip("Toward the light, in the sky image's axes. In the world: %.3f %.3f %.3f.",
							  (double)l->direction_world[0], (double)l->direction_world[1],
							  (double)l->direction_world[2]);
		changed |= color_editor("Color", d->color_linear, &d->intensity, AERON_ENV_MAX_LIGHT_INTENSITY);
		changed |= ImGui::SliderFloat("Intensity", &d->intensity, 0.0f, AERON_ENV_MAX_LIGHT_INTENSITY,
									  "%.3f W/m^2", ImGuiSliderFlags_Logarithmic);
		changed |= ImGui::SliderFloat("Angular radius", &d->angular_radius_degrees, 0.01f, 5.0f, "%.3f deg");
		if (ImGui::Checkbox("Primary", &d->primary)) {
			changed = true;
			for (uint32_t i = 0; i < s->light_count; ++i)
				if (i != index && d->primary)
					s->lights[i].primary = false;
			if (!d->primary)
				d->casts_shadows = false;
		}
		ImGui::SameLine();
		ImGui::BeginDisabled(!d->primary);
		changed |= ImGui::Checkbox("Casts shadows", &d->casts_shadows);
		ImGui::EndDisabled();
		ImGui::SameLine();
		changed |= ImGui::Checkbox("Lens flare", &d->lens_flare);
		if (d->visual == AERON_ENV_SUN_DISC) {
			ImGui::TextUnformatted("Drawn as a disc");
			changed |= ImGui::SliderFloat("Radiance scale", &d->radiance_scale, 0.0f, 16.0f, "%.3f");
			changed |= ImGui::SliderFloat("Glow radius", &d->glow_radius_degrees, 0.0f, 30.0f, "%.2f deg");
			changed |= ImGui::SliderFloat("Glow strength", &d->glow_strength, 0.0f, 16.0f, "%.3f");
		} else if (d->visual == AERON_ENV_SUN_SPRITE) {
			ImGui::Text("Drawn as the sprite %s%s", d->sprite_path, l->sprite ? "" : " (not loaded)");
			changed |= ImGui::SliderFloat("Angular size", &d->angular_size_degrees, 0.01f, 60.0f, "%.2f deg");
			changed |= ImGui::SliderFloat("Sprite strength", &d->sprite_strength, 0.0f,
										  AERON_ENV_MAX_RADIANCE, "%.3f", ImGuiSliderFlags_Logarithmic);
		} else {
			ImGui::TextUnformatted("Not drawn");
		}
		ImGui::TreePop();
	}
	ImGui::PopID();
	return changed;
}

bool fog_layer_editor(AeronEnvironmentFog* fog) {
	AeronEnvironmentFogLayer* layer = &fog->layer;
	bool changed = false;
	ImGui::PushID("layer");
	static const char* side_names[] = { "Off", "Above", "Below" };
	int side = layer->side;
	if (ImGui::Combo("Layer", &side, side_names, 3)) {
		layer->side = static_cast<AeronEnvironmentFogLayerSide>(side);
		if (side != AERON_ENV_FOG_LAYER_NONE && !(layer->fade_m >= AERON_ENV_FOG_MIN_FADE)) {
			layer->fade_m = AERON_ENV_FOG_DEFAULT_FADE;
			layer->up[2] = 1.0f;
			layer->clouds_opacity = fog->clouds.opacity;
		}
		changed = true;
	}
	ImGui::SetItemTooltip("Changes the fog above or below an altitude.\n"
						  "The main settings then apply to the other side.");
	if (layer->side == AERON_ENV_FOG_LAYER_NONE) {
		ImGui::PopID();
		return changed;
	}
	ImGui::Indent();
	const double altitude_min = -AERON_ENV_FOG_MAX_ALTITUDE;
	const double altitude_max = AERON_ENV_FOG_MAX_ALTITUDE;
	changed |= ImGui::DragScalar("Altitude", ImGuiDataType_Double, &layer->altitude_m, 5.0f, &altitude_min,
								 &altitude_max, "%.0f m", ImGuiSliderFlags_AlwaysClamp);
	ImGui::SetItemTooltip("The fog starts to change at this altitude.");
	changed |= ImGui::SliderFloat("Fade", &layer->fade_m, AERON_ENV_FOG_MIN_FADE, AERON_ENV_FOG_MAX_FADE,
								  "%.0f m", ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_AlwaysClamp);
	ImGui::SetItemTooltip("The fog changes over this height, %s from the altitude.",
						  layer->side == AERON_ENV_FOG_LAYER_ABOVE ? "upward" : "downward");
	/* Ignore an edit that makes the direction zero, which isn't valid. */
	float up[3] = { layer->up[0], layer->up[1], layer->up[2] };
	if (ImGui::DragFloat3("Up", up, 0.005f, -1.0f, 1.0f, "%.3f") &&
		up[0] * up[0] + up[1] * up[1] + up[2] * up[2] > 1e-6f) {
		memcpy(layer->up, up, sizeof layer->up);
		changed = true;
	}
	ImGui::SetItemTooltip("Altitudes are measured along this direction, in the world's axes.\n"
						  "Its length doesn't matter.");
	bool no_fog = !(layer->visibility_m > 0.0f);
	if (ImGui::Checkbox("No fog", &no_fog)) {
		/* Start with a haze much thinner than the main fog. */
		const float haze = fog->visibility_m * 10.0f;
		layer->visibility_m = no_fog                                ? 0.0f
							  : haze > AERON_ENV_FOG_MAX_VISIBILITY ? AERON_ENV_FOG_MAX_VISIBILITY
																	: haze;
		changed = true;
	}
	ImGui::BeginDisabled(no_fog);
	changed |= ImGui::SliderFloat("Visibility", &layer->visibility_m, AERON_ENV_FOG_MIN_VISIBILITY,
								  AERON_ENV_FOG_MAX_VISIBILITY, no_fog ? "none" : "%.0f m",
								  ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_AlwaysClamp);
	ImGui::EndDisabled();
	ImGui::BeginDisabled(!fog->clouds.enabled);
	changed |= ImGui::SliderFloat("Coverage", &layer->clouds_coverage, 0.0f, 1.0f, "%.2f",
								  ImGuiSliderFlags_AlwaysClamp);
	ImGui::SetItemTooltip("The share of space that clouds fill on this side. 0 means no clouds.");
	changed |= ImGui::SliderFloat("Cloud opacity", &layer->clouds_opacity, 0.0f,
								  AERON_ENV_FOG_MAX_CLOUD_OPACITY, "%.3f", ImGuiSliderFlags_AlwaysClamp);
	ImGui::EndDisabled();
	ImGui::Unindent();
	ImGui::PopID();
	return changed;
}

bool cloud_shapes_editor(AeronEnvironmentFogClouds* clouds) {
	bool changed = false;
	/* More turbulence than this has no effect. */
	const float most = fminf(AERON_SCENE_FOG_MAX_TURBULENCE * clouds->size_m, AERON_ENV_FOG_MAX_TURBULENCE);
	changed |= ImGui::SliderFloat("Turbulence", &clouds->turbulence_mps, 0.0f, most, "%.2f m/s",
								  ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_AlwaysClamp);
	ImGui::SetItemTooltip("How fast eddies move and reshape the clouds. 0 keeps their shapes fixed.\n"
						  "The most is 1%% of the cloud size. The clouds jump while you move this.");
	ImGui::BeginDisabled(!(clouds->turbulence_mps > 0.0f));
	changed |= ImGui::DragFloat("Rise", &clouds->rise_mps, 0.1f, -AERON_ENV_FOG_MAX_RISE,
								AERON_ENV_FOG_MAX_RISE, "%.1f m/s", ImGuiSliderFlags_AlwaysClamp);
	ImGui::SetItemTooltip("How fast medium puffs rise. Small puffs rise 2.5 times as fast, and large\n"
						  "shapes a third as fast. Needs some turbulence.");
	ImGui::EndDisabled();
	return changed;
}

/* The fog's settings. Taking the color from the sky needs the specular
 * cube. */
bool fog_editor(AeronEnvironmentFog* fog, bool has_specular) {
	bool changed = false;
	if (!ImGui::TreeNodeEx("Fog", ImGuiTreeNodeFlags_DefaultOpen))
		return false;
	if (ImGui::Checkbox("Enabled##fog", &fog->enabled)) {
		if (fog->enabled && !(fog->visibility_m >= AERON_ENV_FOG_MIN_VISIBILITY)) {
			fog->visibility_m = 10000.0f;
			fog->color_from_sky = has_specular;
			fog->intensity = AERON_ENV_FOG_DEFAULT_INTENSITY;
			for (float& channel : fog->color_linear)
				channel = 1.0f;
			fog->start_m = AERON_ENV_FOG_DEFAULT_START;
			fog->lights = AERON_ENV_FOG_DEFAULT_LIGHTS;
			fog->sun_glow = AERON_ENV_FOG_DEFAULT_SUN_GLOW;
		}
		changed = true;
	}
	ImGui::BeginDisabled(!fog->enabled);
	changed |= ImGui::SliderFloat("Visibility", &fog->visibility_m, AERON_ENV_FOG_MIN_VISIBILITY,
								  AERON_ENV_FOG_MAX_VISIBILITY, "%.0f m", ImGuiSliderFlags_Logarithmic);
	ImGui::SetItemTooltip("Objects this far keep 5%% of their light.");
	ImGui::BeginDisabled(!has_specular);
	bool from_sky = fog->color_from_sky && has_specular;
	if (ImGui::Checkbox("Color from the sky", &from_sky)) {
		fog->color_from_sky = from_sky;
		/* The color is black when the file has none. White shows the fog. */
		if (!from_sky && peak_of(fog->color_linear) <= 0.0f)
			for (float& channel : fog->color_linear)
				channel = 1.0f;
		changed = true;
	}
	ImGui::EndDisabled();
	ImGui::BeginDisabled(fog->color_from_sky && has_specular);
	changed |= color_editor("Color", fog->color_linear, &fog->intensity, AERON_ENV_MAX_RADIANCE);
	changed |=
		ImGui::SliderFloat("Intensity##fog", &fog->intensity, 0.0f, AERON_ENV_MAX_RADIANCE, "%.3f W/m^2/sr",
						   ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_AlwaysClamp);
	ImGui::SetItemTooltip("How bright the fog's color is.");
	ImGui::EndDisabled();
	changed |= ImGui::SliderFloat("Sun glow", &fog->sun_glow, 0.0f, AERON_ENV_FOG_MAX_SUN_GLOW, "%.3f",
								  ImGuiSliderFlags_Logarithmic);
	ImGui::SetItemTooltip("Makes the fog brighter toward the primary light.");
	changed |= ImGui::SliderFloat("Start", &fog->start_m, 0.0f, AERON_ENV_FOG_MAX_START, "%.1f m",
								  ImGuiSliderFlags_Logarithmic);
	ImGui::SetItemTooltip("No fog closer to the camera than this, so none inside the cockpit.\n"
						  "Needs the fog volume.");
	changed |= ImGui::SliderFloat("Lights", &fog->lights, 0.0f, AERON_ENV_FOG_MAX_LIGHTS, "%.2f",
								  ImGuiSliderFlags_Logarithmic);
	ImGui::SetItemTooltip("How much lasers, explosions and engines light the fog. 1 is physically\n"
						  "correct. Needs the fog volume.");
	AeronEnvironmentFogClouds* clouds = &fog->clouds;
	if (ImGui::Checkbox("Clouds", &clouds->enabled)) {
		if (clouds->enabled && !(clouds->size_m >= AERON_ENV_FOG_MIN_CLOUD_SIZE)) {
			clouds->opacity = AERON_ENV_FOG_DEFAULT_OPACITY;
			clouds->coverage = AERON_ENV_FOG_DEFAULT_COVERAGE;
			clouds->range_m = AERON_ENV_FOG_DEFAULT_CLOUD_RANGE;
			clouds->size_m = 400.0f;
			clouds->detail = AERON_ENV_FOG_DEFAULT_DETAIL;
			clouds->turbulence_mps = AERON_ENV_FOG_DEFAULT_TURBULENCE;
			clouds->rise_mps = AERON_ENV_FOG_DEFAULT_RISE;
			fog->layer.clouds_opacity = clouds->opacity;
		}
		changed = true;
	}
	ImGui::BeginDisabled(!clouds->enabled);
	changed |= ImGui::SliderFloat("Cloud size", &clouds->size_m, AERON_ENV_FOG_MIN_CLOUD_SIZE,
								  AERON_ENV_FOG_MAX_CLOUD_SIZE, "%.0f m", ImGuiSliderFlags_Logarithmic);
	changed |=
		ImGui::SliderFloat("Cloud opacity", &clouds->opacity, 0.0f, AERON_ENV_FOG_MAX_CLOUD_OPACITY, "%.3f");
	ImGui::SetItemTooltip("How much a cloud as deep as the cloud size hides what's behind it.");
	changed |= ImGui::SliderFloat("Coverage", &clouds->coverage, 0.0f, 1.0f, "%.2f");
	ImGui::SetItemTooltip("The share of space that clouds fill.");
	changed |= ImGui::SliderFloat("Cloud range", &clouds->range_m, AERON_ENV_FOG_MIN_CLOUD_RANGE,
								  AERON_ENV_FOG_MAX_CLOUD_RANGE, "%.0f m", ImGuiSliderFlags_Logarithmic);
	ImGui::SetItemTooltip("Clouds stop this far from the camera.");
	changed |= ImGui::SliderFloat("Detail", &clouds->detail, 0.0f, 1.0f, "%.2f");
	ImGui::SetItemTooltip("Makes the clouds' edges ragged.");
	if (ImGui::DragFloat3("Drift", clouds->drift_mps, 0.1f, -AERON_ENV_FOG_MAX_DRIFT, AERON_ENV_FOG_MAX_DRIFT,
						  "%.1f m/s")) {
		changed = true;
	}
	changed |= cloud_shapes_editor(clouds);
	ImGui::EndDisabled();
	changed |= fog_layer_editor(fog);
	ImGui::EndDisabled();
	ImGui::TreePop();
	return changed;
}

void slot_editor(AeronEnvironmentLibrary* library, EnvSlot* slot) {
	AeronEnvironmentDefinition* s = &slot->prepared.settings;
	bool changed = false;
	changed |= ImGui::SliderFloat("Intensity", &s->intensity, 0.0f, AERON_ENV_MAX_RADIANCE, "%.3f",
								  ImGuiSliderFlags_Logarithmic);
	ImGui::SetItemTooltip("Scales the sky and the light it gives together.");
	if (s->diffuse_path[0]) {
		changed |= ImGui::SliderFloat("Diffuse strength", &s->diffuse_strength, 0.0f,
									  AERON_ENV_MAX_CUBE_STRENGTH, "%.4f", ImGuiSliderFlags_Logarithmic);
		ImGui::SetItemTooltip("1 is the light that the sky gives.");
	}
	if (s->specular_path[0]) {
		changed |= ImGui::SliderFloat("Specular strength", &s->specular_strength, 0.0f,
									  AERON_ENV_MAX_CUBE_STRENGTH, "%.4f", ImGuiSliderFlags_Logarithmic);
		ImGui::SetItemTooltip("1 is the reflection of the sky.");
	}
	changed |= ambient_fill_editor(s->ambient_fill);
	changed |= ImGui::SliderFloat("Yaw", &s->rotation_degrees[0], 0.0f, 360.0f, "%.1f deg");
	changed |= ImGui::SliderFloat("Pitch", &s->rotation_degrees[1], 0.0f, 360.0f, "%.1f deg");
	changed |= ImGui::SliderFloat("Roll", &s->rotation_degrees[2], 0.0f, 360.0f, "%.1f deg");
	if (s->overlay_path[0]) {
		changed |=
			ImGui::SliderFloat("Overlay yaw", &s->overlay_rotation_degrees[0], 0.0f, 360.0f, "%.1f deg");
		changed |=
			ImGui::SliderFloat("Overlay pitch", &s->overlay_rotation_degrees[1], 0.0f, 360.0f, "%.1f deg");
		changed |=
			ImGui::SliderFloat("Overlay roll", &s->overlay_rotation_degrees[2], 0.0f, 360.0f, "%.1f deg");
	}
	for (uint32_t i = 0; i < s->light_count; ++i)
		changed |= light_editor(slot, i);
	changed |= fog_editor(&s->fog, s->specular_path[0] != '\0');
	if (changed) {
		slot->overridden = true;
		env_library_apply(library, slot);
	}
	ImGui::BeginDisabled(!slot->overridden);
	if (ImGui::Button("Reset"))
		env_library_reset(library, slot);
	ImGui::EndDisabled();
	ImGui::SameLine();
	if (ImGui::Button("Copy YAML"))
		copy_yaml(slot);
}

void draw_window(void* user) {
	(void)user;
	AeronEnvironmentLibrary* library = g_library;
	if (g_rows)
		g_rows(g_rows_user);
	if (!library) {
		ImGui::TextDisabled(
			"No environments yet. They load when a flight starts, if environment maps are on.");
		return;
	}
	ImGui::Separator();
	uint64_t bytes = 0;
	for (uint32_t i = 0; i < library->texture_count; ++i)
		bytes += library->textures[i].texture ? library->textures[i].bytes : 0;
	ImGui::Text("Prepared: %u references, %u textures, %.1f MiB", library->slot_count, library->texture_count,
				(double)bytes / (1024.0 * 1024.0));
	if (ImGui::SliderFloat("Sun disc max radiance", &library->sun_max_radiance, 1.0f, 60000.0f, "%.1f",
						   ImGuiSliderFlags_Logarithmic)) {
		if (!(library->sun_max_radiance >= 1.0f))
			library->sun_max_radiance = 1.0f;
		for (uint32_t i = 0; i < library->slot_count; ++i)
			if (library->slots[i].available)
				env_library_apply(library, &library->slots[i]);
	}
	/* A renderer setting for every environment (AeronScene_SetFogQuality),
	 * so it isn't part of the fog's settings. */
	static const char* volume_names[] = { "Low", "Medium", "High" };
	int volume = AeronScene_FogQuality();
	if (ImGui::Combo("Fog quality", &volume, volume_names, 3))
		AeronScene_SetFogQuality(volume);
	ImGui::SetItemTooltip("Medium and up add the clouds, the fog's start, and the light of\n"
						  "lasers, explosions and engines in the fog. High also adds the\n"
						  "ships' shadows in the sun glow.");
	bool cloud_sunlight = AeronScene_FogCloudSunlight() != 0;
	if (ImGui::Checkbox("Sunlit clouds", &cloud_sunlight))
		AeronScene_SetFogCloudSunlight(cloud_sunlight);
	ImGui::SetItemTooltip("Lights the fog's clouds with the primary light, and makes them\n"
						  "shadow each other and the sun glow. This is only for testing.");
	ImGui::BeginDisabled(library->reload_requested);
	if (ImGui::Button(library->reload_requested ? "Reload pending" : "Reload"))
		AeronEnvironmentLibrary_RequestReload(library);
	ImGui::EndDisabled();
	if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
		ImGui::SetTooltip("Reads the environment files again, after a new bake.");

	for (uint32_t i = 0; i < library->slot_count; ++i) {
		EnvSlot* slot = &library->slots[i];
		const bool active = library->active == static_cast<int32_t>(i);
		char header[160];
		snprintf(header, sizeof header, "%u: %s%s%s%s###slot%u", i, slot->reference.environment,
				 slot->reference.has_rotation ? " (rotated)" : "", active ? " [active]" : "",
				 !slot->available ? " [unavailable]" : (slot->overridden ? " [edited]" : ""), i);
		if (!ImGui::CollapsingHeader(header, active ? ImGuiTreeNodeFlags_DefaultOpen : 0))
			continue;
		ImGui::PushID(static_cast<int>(i));
		if (!slot->available) {
			ImGui::TextWrapped("Unavailable: %s", slot->failure);
			ImGui::PopID();
			continue;
		}
		const AeronEnvironmentDefinition* d = slot->prepared.definition;
		ImGui::Text("Sky: %s", d->radiance_path[0] ? "from the environment" : "the game's backdrops");
		ImGui::Text("Directional lights: from %s",
					d->has_directional_lights ? "the environment" : "the game");
		texture_row(library, "Radiance", d->radiance_path);
		texture_row(library, "Diffuse", d->diffuse_path);
		texture_row(library, "Specular", d->specular_path);
		if (d->overlay_path[0])
			texture_row(library, "Overlay", d->overlay_path);
		if (slot->reference.has_rotation)
			ImGui::Text("Reference rotation: %.1f %.1f %.1f", (double)slot->reference.rotation_degrees[0],
						(double)slot->reference.rotation_degrees[1],
						(double)slot->reference.rotation_degrees[2]);
		slot_editor(library, slot);
		ImGui::PopID();
	}
}

} // namespace

extern "C" void env_debug_detach(AeronEnvironmentLibrary* library) {
	if (g_library == library) {
		g_library = nullptr;
		g_rows = nullptr;
		g_rows_user = nullptr;
	}
}

extern "C" void AeronEnvironmentLibrary_RegisterDebugTool(AeronEnvironmentLibrary* library,
														  AeronEnvironmentDebugRowsFn rows, void* user) {
	g_library = library;
	g_rows = rows;
	g_rows_user = user;
	if (!g_registered && Aeron_DebugUiAvailable()) {
		AeronDebugWindowDesc desc = {};
		desc.menu = "Lighting";
		desc.title = "Environment";
		desc.draw = draw_window;
		desc.width = 520.0f;
		desc.height = 560.0f;
		Aeron_DebugAddWindow(&desc);
		g_registered = true;
	}
}
