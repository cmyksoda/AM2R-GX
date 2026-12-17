#ifndef AM2R_WII_AUDIO_SYSTEM_H
#define AM2R_WII_AUDIO_SYSTEM_H

#include "audio_system.h"
#include "data_win.h"

/* AESND-backed audio: embedded WAV SFX from data.win, external OGG music streamed via stb_vorbis. */
AudioSystem* WiiAudioSystem_create(DataWin* dataWin);

/* Backs the audio_is_paused builtin (patch 0010). */
bool WiiAudio_isPaused(AudioSystem* audio, int32_t idOrSound);

/* Reads and converts an embedded sound now, so its first play doesn't wait on the card. */
void WiiAudio_prefetch(AudioSystem* audio, int32_t soundIndex);

/* The runner's pendingRoom: while a room load is due, the music decoder outranks the game so the load can't
 * starve it. */
void WiiAudio_followRoomLoads(AudioSystem* audio, const int32_t* pendingRoom);

#endif
