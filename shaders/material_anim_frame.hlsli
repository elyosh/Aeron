#ifndef AERON_SCENE_MATERIAL_ANIM_FRAME_HLSLI
#define AERON_SCENE_MATERIAL_ANIM_FRAME_HLSLI

/*
 * The flipbook frame that a material shows. The PBR shader and the emissive
 * light's colour pass both use it, so they pick the same frames. Include
 * after material_anim.hlsli. The includer defines AERON_ANIM_ONSET(state)
 * as the time, in seconds, when player state `state` last became set.
 */

/* Returns the playing frame record of a layer's flipbooks, or 0 when none
 * plays or when the frame is missing from its library. `flipbook` gets the
 * flipbook record: the first one whose state is active, timed from when
 * its state last became set. For a flipbook that blends its frames, `next`
 * gets the frame record that the playing frame blends into, and `blend`
 * how much of it shows. `blend` is 0 for other flipbooks, and when the next
 * frame is missing from its library. */
uint material_anim_layer_frame(uint4 anim, uint layer, uint state_mask, float time, out uint flipbook,
                               out uint next, out float blend)
{
    flipbook = material_anim_select(anim.y & 0xFFFFu, anim.y >> 16, layer, state_mask);
    uint state = AERON_ANIM_RECORD(flipbook).x & 0x1Fu;
    float onset = state == AERON_ANIM_STATE_ALWAYS ? 0.0f : AERON_ANIM_ONSET(state);
    float t = time - onset;
    uint frame = flipbook != 0u ? material_anim_frame(flipbook, t) : 0u;
    next  = frame;
    blend = 0.0f;
    if (frame == 0u || (AERON_ANIM_RECORD(frame).x & 0xFFFu) == AERON_ANIM_NO_LAYER)
        return 0u;
    next = material_anim_next_frame(flipbook, frame);
    if (next != frame && (AERON_ANIM_RECORD(next).x & 0xFFFu) != AERON_ANIM_NO_LAYER)
        blend = material_anim_frame_progress(flipbook, frame, t);
    return frame;
}

#endif /* AERON_SCENE_MATERIAL_ANIM_FRAME_HLSLI */
