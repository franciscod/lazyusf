#ifndef _AUDIO_H_
#define _AUDIO_H_

uint32_t AiReadLength(void);
void AiLenChanged(void);
void AiDacrateChanged(uint32_t value);
void InitAudio(void);
void DoneAudio(void);
void OpenSound(void);
void CloseSound(void);
void StopPlaybackDevice(void);
void StartPlaybackDevice(void);
double AudioQueuedMs(void);

extern int8_t useFlac;
extern int8_t playingback;
extern uint32_t SampleRate;
extern volatile int paused;
extern volatile int audio_parked;

#endif
