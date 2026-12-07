/** @file
 * The host (the Linux CPU): its state as Linux reports it, its power, and the
 * MCU's response to it going down. The only place that switches its rails.
 */
#pragma once
#include <furi.h>

#define RECORD_HOST "host"

typedef struct Host Host;

/** Wire values of the CPU state register, shared with the Linux driver */
typedef enum {
    CpuStateUnknown, /**< Unknown CPU state */
    CpuStateBootloader, /**< Set by the MCU/bootloader itself */
    CpuStateKernelInit, /**< This driver has probed */
    CpuStateOnline, /**< Userspace up / resumed from suspend */
    CpuStateSuspendReq, /**< Userspace preparing to suspend */
    CpuStateSuspend, /**< Kernel about to suspend */
    CpuStateRebootReq, /**< Userspace preparing to reboot */
    CpuStatePoweroffReq, /**< Userspace preparing to power off */
    CpuStateShuttingDown, /**< Kernel reboot/power-off in progress */
    CpuStatePoweredOff, /**< Safe to cut power to the PMIC */
    CpuStateRestarting, /**< Safe to power-cycle the PMIC */
    CpuStateKexecReq, /**< Userspace preparing to kexec */
    CpuStatePivotReq, /**< Userspace preparing to switch root */
    CpuStateNumStates,
} CpuState;

/* MCU response to the host going down; wire values of the reset mode register */
typedef enum {
    HostResetResponseDisabled, /* Ignore host shutdown (default) */
    HostResetResponseResetMcu, /* Switch: cut host power and boot the staged image; without one, as Disabled */
    HostResetResponseCount,
} HostResetResponse;

/** The host as its screen shows it; published on host_get_pubsub(). Its frames
 * are shown only in Running and NotResponding. */
typedef enum {
    HostStateOff, /**< Rails off */
    HostStateStarting, /**< Powered or restarted, by the MCU or by itself: until a kernel reports a live state */
    HostStateRunning, /**< A kernel reported, or the host was found powered after an MCU reset */
    HostStateNotResponding, /**< Powered, but Linux has not written its CPU state in time */
    HostStateMaskrom, /**< Powered into the SoC maskrom: until a kernel reports a live state */
    HostStateHandover, /**< The boot loader hands over by switch root or kexec: until the next live state, normally the new root's online */
} HostState;

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Power the host unless it already is, and hand it the main expander. A
 * running host is asked to send its screen again. Call with the frame
 * receiver up.
 */
void host_power_on(Host* instance);
/** Put PD and the charger back to defaults and cut the host rails. */
void host_power_off(Host* instance);
/** Cut the host rails and power it again. */
void host_power_restart(Host* instance);
/** Power the host into the SoC maskrom; the strap is released after a second. */
void host_power_maskrom(Host* instance);

/** Restarts the MCU into the boot ROM's USB drive, PD and the charger reset
 * first; a running host stays up. Does not return. */
void host_enter_bootloader(Host* instance);

/** Power-cycles the whole device through the charger, PD and the charger reset
 * first. Returns false when the charger refuses; PD and the charger stay reset. */
bool host_system_reboot(Host* instance);

/** Read the persistent host-screen autostart setting (enabled by default). */
bool host_get_cpu_app_autostart(bool* enabled);
/** Change autostart for future automatic launches. Returns true on successful storage. */
bool host_set_cpu_app_autostart(bool enabled);

HostState host_get_state(Host* instance);

/** Publishes the new HostState on every change, from the host thread. On entering
 * Running from a state whose frames did not count it asks the host for its screen. */
FuriPubSub* host_get_pubsub(Host* instance);

#ifdef __cplusplus
}
#endif
