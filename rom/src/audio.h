/* audio.h -- DMG APU chiptune SFX for the OpenUI cartridge. */

#ifndef OPENUI_AUDIO_H
#define OPENUI_AUDIO_H

#include <stdint.h>

/* Power on the APU, load the channel-3 wave, silence all channels. */
void audio_init(void);

/* Advance the 60Hz sequencer; call once per frame from the main loop. */
void audio_update(void);

void sfx_tick(void);      /* a widget row arrived over the link cable      */
void sfx_move(void);      /* focus moved                                   */
void sfx_confirm(void);   /* BUTTON pressed / TOGGLE flipped / tab opened  */
void sfx_chord(void);     /* stream complete: C major triad                */
void sfx_error(void);     /* framing error / rejected interaction          */

#endif /* OPENUI_AUDIO_H */
