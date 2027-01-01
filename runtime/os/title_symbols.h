// Title addresses the runtime needs (tools/recomp/config/<title>/symbols.txt, emitted by the
// recompiler into generated/title_symbols.cpp). A name missing from the title config is a link
// error, not a silent zero. The names from TitleIdLow on belong to the game itself; the discs differ in all of them.
#pragma once
#include <cstdint>

namespace shsm::sym {
extern const uint32_t r2, r13, stack_top;
extern const uint32_t OSSaveContext, OSLoadContext, OSSetCurrentContext, OSClearContext, OSInitContext;
extern const uint32_t SelectThread, OSExitThread, __OSThreadInit, OSInitThreadQueue, OSCreateThread, OSResumeThread,
    OSSuspendThread, OSSleepThread, OSWakeupThread, OSJoinThread, OSYieldThread;
extern const uint32_t RunQueue, RunQueueBits, RunQueueHint, Reschedule, SwitchThreadCallback, IdleContext,
    DefaultThread;
extern const uint32_t DBInit, OSExceptionInit, __OSDispatchInterrupt, __OSInterruptInit, __OSSetInterruptHandler, __OSUnmaskInterrupts,
    DecrementerExceptionCallback, GXTokenInterruptHandler, __OSInitAlarm, OSCreateAlarm, OSSetAlarm, __AIClockInit;
extern const uint32_t WPADChannelBlocks, WPADDecryptExtension, WPADExtAddTable, WPADExtXorTable;
extern const uint32_t TitleIdLow, Region;  // Region as in SYSCONF's IPL / DVD region: 0 USA, 1 Europe (os/title.h)
extern const uint32_t GXTokenCallback, GXPeRegs, RemoteSleepMinutes, RemoteSleepRead;
extern const uint32_t PointerLoopEnd, PointerData, Controls, ThrowReadFirst, ThrowReadLast, ThrowReadCaught, PullRead, TurnRead, MotionObject;
extern const uint32_t UiObject, TextTable, CanvasClass, ButtonClass, TextClass, ButtonEnter, ButtonLeave, ButtonClick, CanvasGone1, CanvasGone2;
extern const uint32_t SnowTest, SnowList, RasterExtension, ClockMinStep, GpuWaitSet, GpuWaitLeft, FrameTime;
extern const uint32_t BorderPlaceRead, IconDraw, IconListRead, IconOpacityRead, IconSizeRead, IconSizes;
extern const uint32_t CameraFov, PlayerCameraClass;
extern const uint32_t UiPage, UiPhoneMode, CutsceneClock, CutsceneSoundHeld;  // offsets

// The low half of a load relative to r13, as the compiler writes the address of a small variable.
inline uint32_t sda(uint32_t address) { return (address - r13) & 0xFFFF; }
}  // namespace shsm::sym

namespace shsm::os {
// Fixed low-memory OS globals (Revolution SDK, same on every title).
constexpr uint32_t kCurrentContextPhys = 0x800000C0;
constexpr uint32_t kCurrentContext = 0x800000D4;
constexpr uint32_t kActiveHead = 0x800000DC;
constexpr uint32_t kActiveTail = 0x800000E0;
constexpr uint32_t kCurrentThread = 0x800000E4;
// OSContext / OSThread offsets of this SDK build, read from the disassembly of __OSThreadInit,
// OSCreateThread, SelectThread and OSSave / OSLoadContext (docs/DISCOVERY.md).
constexpr uint32_t kCtxCr = 0x80, kCtxLr = 0x84, kCtxCtr = 0x88, kCtxXer = 0x8C, kCtxFpr = 0x90, kCtxFpscr = 0x194,
                   kCtxSrr0 = 0x198, kCtxSrr1 = 0x19C, kCtxState = 0x1A2, kCtxGqr = 0x1A4, kCtxPsf = 0x1C8;
constexpr uint32_t kThState = 0x2C8, kThAttr = 0x2CA, kThSuspend = 0x2CC, kThPrio = 0x2D0, kThQueue = 0x2DC,
                   kThNext = 0x2E0, kThPrev = 0x2E4, kThActiveNext = 0x2FC, kThStackBase = 0x304,
                   kThStackEnd = 0x308;
}  // namespace shsm::os
