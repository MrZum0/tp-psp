#pragma once

/* No-op Tracy profiler macros for Sony PSP release runtime */
#ifndef ZoneScoped
#define ZoneScoped
#endif
#ifndef ZoneScopedN
#define ZoneScopedN(name) (void)0
#endif
#ifndef ZoneScopedC
#define ZoneScopedC(color) (void)0
#endif
#ifndef ZoneScopedNC
#define ZoneScopedNC(name, color) (void)0
#endif
#ifndef ZoneText
#define ZoneText(txt, size) (void)0
#endif
#ifndef ZoneName
#define ZoneName(txt, size) (void)0
#endif
#ifndef FrameMark
#define FrameMark (void)0
#endif
#ifndef FrameMarkNamed
#define FrameMarkNamed(name) (void)0
#endif
#ifndef TracyPlot
#define TracyPlot(name, val) (void)0
#endif
#ifndef TracyMessage
#define TracyMessage(txt, size) (void)0
#endif
#ifndef TracyMessageL
#define TracyMessageL(txt) (void)0
#endif
#ifndef TracyAlloc
#define TracyAlloc(ptr, size) (void)0
#endif
#ifndef TracyFree
#define TracyFree(ptr) (void)0
#endif
