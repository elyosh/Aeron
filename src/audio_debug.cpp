/*
 * Audio debug window: the output format, the spatial mode and the HRTF data
 * set, the voices, and the time spent mixing. Built only with AERON_DEBUG_UI.
 */

#include "audio_debug.h"

#include "aeron/audio.h"
#include "aeron/debug.h"

#include <imgui.h>

namespace {

void draw_window(void* user) {
	(void)user;
	AeronAudioDebugInfo info;
	Aeron_AudioGetDebugInfo(&info);
	ImGui::Text("Output: %d channels, F32, 48000 Hz", info.out_channels);
	if (info.device_channels > 0)
		ImGui::Text("Device: %d channels", info.device_channels);
	else
		ImGui::TextDisabled("Device: channel count unknown");

	int headphones = info.headphones;
	ImGui::TextUnformatted("Positional sounds:");
	ImGui::SameLine();
	ImGui::RadioButton("Speakers", &headphones, 0);
	ImGui::SameLine();
	ImGui::RadioButton("Headphones (HRTF)", &headphones, 1);
	bool air = info.air_absorption > 0.0f;
	ImGui::Checkbox("Air absorption", &air);
	ImGui::SetItemTooltip("Far sounds lose their high frequencies.");
	if (headphones != info.headphones || air != (info.air_absorption > 0.0f)) {
		AeronAudioSpatialSettings settings = {};
		settings.mode           = headphones ? AERON_AUDIO_OUTPUT_HEADPHONES : AERON_AUDIO_OUTPUT_SPEAKERS;
		settings.air_absorption = air ? 1.0f : 0.0f;
		Aeron_AudioSetSpatialSettings(&settings);
	}
	if (info.hrtf_responses > 0)
		ImGui::Text("HRTF data set: %d responses of %d taps", info.hrtf_responses, info.hrtf_taps);
	else
		ImGui::TextDisabled("HRTF data set: none loaded");
	ImGui::Text("Voices: %d, %d of them positional", info.voices, info.positional_voices);

	ImGui::Separator();
	ImGui::Text("Mixing time: %.1f%% on average, %.1f%% at most", info.mix_load_average * 100.0f,
				info.mix_load_peak * 100.0f);
	ImGui::SetItemTooltip("Over the last second, as a share of the length of the audio mixed.");
}

} // namespace

extern "C" void Aeron_AudioRegisterDebugTool(void) {
	static bool registered = false;
	if (!registered) {
		AeronDebugWindowDesc desc = {};
		desc.menu                 = "Audio";
		desc.title                = "Audio";
		desc.draw                 = draw_window;
		desc.width                = 380.0f;
		Aeron_DebugAddWindow(&desc);
		registered = true;
	}
}
