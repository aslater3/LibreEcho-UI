#ifndef LIBREECHO_MIC_BEAM_GROUP_H
#define LIBREECHO_MIC_BEAM_GROUP_H

/*
 * Private constants for the separate, strictly opt-in experimental overlapping
 * three-beam group selector.  Off by default so existing fixed-beam selection
 * remains bit-for-bit identical unless explicitly enabled.
 *
 * Independently designed: pools the existing superdirective beams' running SNR
 * scores across each beam's 3-beam azimuth neighbourhood [b-1, b, b+1] with
 * weights (0.25, 0.50, 0.25), and applies a bounded 12-hop (96 ms) post-switch
 * hold so talkers positioned midway between two fixed beams stabilize without
 * resetting the switch counter on adjacent-beam jitter.
 */
#define LE_BEAM_GROUP_CENTRE_WEIGHT 0.50f
#define LE_BEAM_GROUP_NEIGHBOUR_WEIGHT 0.25f
#define LE_BEAM_GROUP_HOLD_HOPS 12U

#endif
