/*
 * tp_hwbridge_abi.h
 * Shared C ABI between Sony PSP kernel bridge (tp_hwbridge.prx), user-mode ME coordinator
 * (me_psp.cpp), and Media Engine bare-metal worker (me_worker_psp.cpp).
 *
 * Media Engine boot/cache protocol adapted from mcidclan's MIT-licensed
 * psp-media-engine-custom-core (Copyright (c) 2025-2026 m-c/d / mcidclan).
 */

#ifndef TP_HWBRIDGE_ABI_H
#define TP_HWBRIDGE_ABI_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TP_HWBRIDGE_MAGIC 0x54504D45u /* "TPME" */
#define TP_ME_SUBFRAME_SAMPLES 80
#define TP_ME_MAX_AUDIO_VOICES 24
#define TP_ME_DECODE_BUF_SIZE 512

typedef struct TpHwBridgeStartArgs {
    uint32_t magic;           /* TP_HWBRIDGE_MAGIC */
    uint32_t meWorkerEntry;   /* Address of tp_psp_me_worker_main(uint32_t mailboxUncached) */
    uint32_t mailboxUncached; /* Uncached address (0x40000000 | &g_meMailboxStorage) */
} TpHwBridgeStartArgs;

typedef enum TpMeJobKind {
    TP_ME_JOB_NONE = 0,
    TP_ME_JOB_AUDIO_SUBFRAME = 1,
    TP_ME_JOB_SKIN_SEAM = 2,
    TP_ME_JOB_TEX_DECODE = 3,
    TP_ME_JOB_GENERIC_FN = 4,
} TpMeJobKind;

/* 64-byte cache-line-aligned mailbox accessed ONLY via uncached alias (0x40000000 | addr) */
typedef struct __attribute__((aligned(64))) TpMeMailbox {
    uint32_t state;      /* 0 = idle, 1 = pending, 2 = running, 3 = done */
    uint32_t online;     /* Set to 1 by ME worker immediately after boot */
    uint32_t jobKind;    /* TpMeJobKind */
    uint32_t fnAddr;     /* Used by TP_ME_JOB_GENERIC_FN */
    uint32_t argAddr;    /* Pointer to job struct (cached address; ME invalidates D-cache) */
    uint32_t argSize;    /* Byte size of job struct for targeted D-cache maintenance */
    uint32_t jobsDone;   /* Total completed ME jobs */
    uint32_t heartbeat;  /* Incremented on boot and each completed job */
    uint32_t pad[8];
} TpMeMailbox;

/* Self-contained per-voice DSP descriptor for Media Engine parallel audio synthesis */
typedef struct TpMeAudioVoice {
    /* Source wave/ARAM addressing */
    const uint8_t* baseStorage; /* Main RAM sample base or virtual ARAM storage base */
    uint32_t waveOffset;        /* Byte offset within baseStorage (mWaveAramAddress for ARAM, 0 for main) */
    uint32_t aramLimit;         /* Upper byte bound for baseStorage */
    uint32_t samplePos;
    uint32_t samplesLeft;
    uint32_t endSample;
    uint32_t loopStartSample;
    uint16_t pitch;
    uint16_t samplesPerBlock;
    uint16_t bytesPerBlock;
    uint16_t filterMode;
    uint16_t iirCutoff;
    int16_t iirCoefs[4];
    int16_t loopPenult;
    int16_t loopLast;
    uint8_t isOsc;
    uint8_t loopFlag;
    uint8_t resetFlag;
    uint8_t isFinished;
    uint8_t voiceIndex;
    uint8_t pad0[3];

    /* Persistent decoder/filter state (carried across subframes by audio_psp) */
    int16_t hist0;
    int16_t hist1;
    int16_t resamplePrev;
    uint16_t oscPhase;
    int32_t decodeBufCount;
    float resamplePos;
    float prevLpOut;
    float prevLpIn;
    float biqIn1;
    float biqIn2;
    float biqOut1;
    float biqOut2;

    /* Stereo volume ramp for this subframe */
    float startGainL;
    float endGainL;
    float startGainR;
    float endGainR;

    /* Small leftover decoded PCM ring */
    int16_t decodeBuf[TP_ME_DECODE_BUF_SIZE];
} TpMeAudioVoice;

typedef struct __attribute__((aligned(64))) TpMeAudioJob {
    uint32_t voiceCount;
    float prevMasterVol;
    float masterVol;
    const int16_t* extInterleaved; /* Optional 32 kHz stereo stream (80 frames) */
    int16_t evolvingHarmonic[64];
    TpMeAudioVoice voices[TP_ME_MAX_AUDIO_VOICES];
    int16_t outInterleaved[TP_ME_SUBFRAME_SAMPLES * 2];
} TpMeAudioJob;

/* Cross-bone seam vertex skinning job for Media Engine */
typedef struct TpMeSkinInVert {
    float u, v;
    uint32_t color;
    float x, y, z;
    uint8_t mtxSlot;
    uint8_t pad0;
    uint16_t pad1;
} TpMeSkinInVert;

typedef struct TpMeSkinOutVert {
    float u, v;
    uint32_t color;
    float x, y, z;
} TpMeSkinOutVert;

typedef struct __attribute__((aligned(64))) TpMeSkinJob {
    float posMtx[10][3][4];
    const TpMeSkinInVert* src;
    TpMeSkinOutVert* dst;
    uint32_t count;
    uint32_t defaultClr;
    uint32_t hasVertColor;
    uint32_t pad;
} TpMeSkinJob;

/* Runtime GameCube texture decode + PSP 16x8 swizzle job for Media Engine */
typedef struct __attribute__((aligned(64))) TpMeTexJob {
    const uint8_t* src;
    uint32_t srcBytes;
    const uint8_t* tlut;
    uint32_t tlutFmt;
    uint32_t tlutEntries;
    uint32_t gxFmt;
    uint16_t srcW;
    uint16_t srcH;
    uint16_t dstW;
    uint16_t dstH;
    uint16_t pspPsm;     /* 0=5650, 2=4444, 3=8888, 6=DXT1 */
    uint16_t swizzle;
    uint8_t* scratchBuf; /* Temp linear buffer (>= dstW * dstH * bpp) */
    uint8_t* outBuf;     /* Final output buffer (same size) */
    int32_t result;      /* 1 on success, 0 on unsupported format */
    uint32_t pad;
} TpMeTexJob;

#ifdef __cplusplus
}
#endif

#endif /* TP_HWBRIDGE_ABI_H */
