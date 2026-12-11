/* audio.c -- four channel DMG APU sound effects.
 *
 * Channel 1 / 2 : square wave arpeggios and clicks
 * Channel 3     : 32 sample triangle wave, bass notes of the completion chord
 * Channel 4     : noise, used for the streamed-widget tick and the error buzz
 *
 * The APU's own envelopes and length counters shape each note; the sequencer
 * below only decides *when* a channel is re-triggered, at one step per frame
 * (60 Hz), so a "frames" field of 2 is a 33 ms note.
 */

#include <gb/gb.h>
#include <stdint.h>

#include "audio.h"

#define SFX_REST 0U

/* Register values for 2048 - 131072/hz, C4..G6 (0 = rest). */
#define N_C4 1U
#define N_D4 2U
#define N_E4 3U
#define N_F4 4U
#define N_G4 5U
#define N_A4 6U
#define N_B4 7U
#define N_C5 8U
#define N_D5 9U
#define N_E5 10U
#define N_G5 11U
#define N_A5 12U
#define N_C6 13U
#define N_E6 14U
#define N_G6 15U

static const uint16_t note_freq[16] = {
    0U,     /* rest          */
    1547U,  /* C4  261.6 Hz  */
    1602U,  /* D4  293.7 Hz  */
    1650U,  /* E4  329.6 Hz  */
    1673U,  /* F4  349.2 Hz  */
    1714U,  /* G4  392.0 Hz  */
    1750U,  /* A4  440.0 Hz  */
    1783U,  /* B4  493.9 Hz  */
    1798U,  /* C5  523.3 Hz  */
    1825U,  /* D5  587.3 Hz  */
    1849U,  /* E5  659.3 Hz  */
    1881U,  /* G5  784.0 Hz  */
    1899U,  /* A5  880.0 Hz  */
    1923U,  /* C6 1046.5 Hz  */
    1949U,  /* E6 1318.5 Hz  */
    1964U   /* G6 1568.0 Hz  */
};

typedef struct {
    uint8_t ch;     /* 1..3 = tone, 4 = noise (note is a raw NR43 value) */
    uint8_t note;   /* note_freq index, or NR43 polynomial for channel 4 */
    uint8_t vol;    /* 0..15 envelope starting volume                    */
    uint8_t frames; /* frames this step is held                          */
} sound_step;

/* Streamed widget tick: one short noise grain. */
static const sound_step seq_tick[] = {
    { 4U, 0x54U, 7U, 2U }
};

/* Cursor move: 1-frame high square blip. */
static const sound_step seq_move[] = {
    { 1U, N_C6, 9U, 1U },
    { 4U, 0x6AU, 4U, 2U }
};

/* Button confirm: C5-E5-G5-C6 arpeggio, the last note rings. */
static const sound_step seq_confirm[] = {
    { 1U, N_C5, 8U, 1U },
    { 2U, N_E5, 8U, 1U },
    { 1U, N_G5, 9U, 1U },
    { 2U, N_C6, 11U, 6U }
};

/* Stream complete: C major triad, triangle bass under two squares. */
static const sound_step seq_chord[] = {
    { 3U, N_C4, 4U, 1U },
    { 2U, N_E5, 7U, 1U },
    { 1U, N_G5, 8U, 1U },
    { 2U, N_C6, 10U, 8U },
    { 1U, N_G5, 4U, 4U },
    { 0U, SFX_REST, 0U, 18U }
};

/* Rejected interaction / framing error: low noise and a falling buzz. */
static const sound_step seq_error[] = {
    { 4U, 0x2EU, 13U, 2U },
    { 1U, N_C4, 13U, 2U },
    { 4U, 0x3EU, 12U, 2U },
    { 1U, N_D4, 12U, 2U },
    { 4U, 0x4EU, 10U, 2U },
    { 1U, N_C4, 10U, 2U }
};

static const uint8_t wave_triangle[16] = {
    0x01U, 0x23U, 0x45U, 0x67U, 0x89U, 0xABU, 0xCDU, 0xEFU,
    0xFEU, 0xDCU, 0xBAU, 0x98U, 0x76U, 0x54U, 0x32U, 0x10U
};

static const sound_step *seq;
static uint8_t seq_left;
static uint8_t seq_wait;

static void note_on(uint8_t ch, uint8_t note, uint8_t vol)
{
    uint16_t f;
    uint8_t lo, hi;

    if (ch == 0U)
        return;

    if (ch == 4U)
    {
        NR41_REG = 0x00U;
        NR42_REG = (uint8_t)((vol << 4) | 0x05U);
        NR43_REG = note;
        NR44_REG = 0x80U;
        return;
    }

    f = (note < 16U) ? note_freq[note] : 0U;
    lo = (uint8_t)(f & 0xFFU);
    hi = (uint8_t)((f >> 8) & 0x07U);

    if (f == 0U)
    {
        /* Rest step for a tone channel: stop it. */
        if (ch == 1U)
            NR12_REG = 0x00U;
        else if (ch == 2U)
            NR22_REG = 0x00U;
        else
            NR32_REG = 0x00U;
        return;
    }

    switch (ch)
    {
    case 1U:
        NR10_REG = 0x00U;
        NR11_REG = 0x80U;                               /* 50% duty, no length */
        NR12_REG = (uint8_t)((vol << 4) | 0x02U);       /* decay, pace 2       */
        NR13_REG = lo;
        NR14_REG = (uint8_t)(0x80U | hi);
        break;
    case 2U:
        NR21_REG = 0x80U;
        NR22_REG = (uint8_t)((vol << 4) | 0x02U);
        NR23_REG = lo;
        NR24_REG = (uint8_t)(0x80U | hi);
        break;
    default:
        NR30_REG = 0x80U;
        NR31_REG = 0x00U;
        NR32_REG = 0x20U;                               /* 100% wave volume    */
        NR33_REG = lo;
        NR34_REG = (uint8_t)(0x80U | hi);
        break;
    }
}

static void play(const sound_step *s, uint8_t n)
{
    seq = s;
    seq_left = n;
    seq_wait = 0U;
}

void audio_init(void)
{
    uint8_t i;

    NR52_REG = 0x80U;      /* APU on                    */
    NR50_REG = 0x77U;      /* both outputs, full volume */
    NR51_REG = 0xFFU;      /* all four channels to both */

    NR10_REG = 0x00U;
    NR11_REG = 0x00U;
    NR12_REG = 0x00U;
    NR21_REG = 0x00U;
    NR22_REG = 0x00U;
    NR30_REG = 0x00U;
    NR31_REG = 0x00U;
    NR32_REG = 0x00U;
    NR41_REG = 0x00U;
    NR42_REG = 0x00U;

    for (i = 0; i < 16U; i++)
        AUD3WAVE[i] = wave_triangle[i];

    NR30_REG = 0x80U;
    seq = 0;
    seq_left = 0U;
    seq_wait = 0U;
}

void audio_update(void)
{
    const sound_step *s;

    if (seq == 0)
        return;

    if (seq_wait != 0U)
    {
        seq_wait--;
        return;
    }

    if (seq_left == 0U)
    {
        seq = 0;
        return;
    }

    s = seq++;
    seq_left--;
    seq_wait = s->frames;
    note_on(s->ch, s->note, s->vol);
}

void sfx_tick(void)
{
    play(seq_tick, (uint8_t)(sizeof(seq_tick) / sizeof(seq_tick[0])));
}

void sfx_move(void)
{
    play(seq_move, (uint8_t)(sizeof(seq_move) / sizeof(seq_move[0])));
}

void sfx_confirm(void)
{
    play(seq_confirm, (uint8_t)(sizeof(seq_confirm) / sizeof(seq_confirm[0])));
}

void sfx_chord(void)
{
    play(seq_chord, (uint8_t)(sizeof(seq_chord) / sizeof(seq_chord[0])));
}

void sfx_error(void)
{
    play(seq_error, (uint8_t)(sizeof(seq_error) / sizeof(seq_error[0])));
}
