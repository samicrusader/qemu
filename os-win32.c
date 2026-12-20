/*
 * os-win32.c
 *
 * Copyright (c) 2003-2008 Fabrice Bellard
 * Copyright (c) 2010 Red Hat, Inc.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#include "qemu/osdep.h"
#include <windows.h>
#include <mmsystem.h>
#include "system/runstate.h"

static BOOL WINAPI qemu_ctrl_handler(DWORD type)
{
    qemu_system_shutdown_request(SHUTDOWN_CAUSE_HOST_SIGNAL);
    /* Windows 7 kills application when the function returns.
       Sleep here to give QEMU a try for closing.
       Sleep period is 10000ms because Windows kills the program
       after 10 seconds anyway. */
    Sleep(10000);

    return TRUE;
}

static TIMECAPS mm_tc;

static void os_undo_timer_resolution(void)
{
    timeEndPeriod(mm_tc.wPeriodMin);
}

/*
 * Windows 11 ignores a process's timeBeginPeriod() request while it is
 * power-throttled (EcoQoS) - e.g. when its window is occluded or minimised,
 * or it was started from a service.  QEMU's timers then only fire on the
 * default ~10-16 ms tick, so a guest whose clock runs off a fast periodic
 * interrupt (NT 4.0's MP HAL uses the CMOS RTC at up to 1024 Hz) loses most
 * of its ticks.  Opt out of timer-resolution and execution-speed throttling.
 * Looked up at run time: older MinGW headers lack the declarations.
 */
typedef struct {
    ULONG Version;
    ULONG ControlMask;
    ULONG StateMask;
} QemuPowerThrottlingState;

static void os_disable_power_throttling(void)
{
    typedef BOOL (WINAPI *SetProcessInformationFn)(HANDLE, int, LPVOID, DWORD);
    SetProcessInformationFn fn;
    QemuPowerThrottlingState st = {
        .Version = 1,                     /* PROCESS_POWER_THROTTLING_CURRENT_VERSION */
        .ControlMask = 0x1 | 0x4,         /* EXECUTION_SPEED | IGNORE_TIMER_RESOLUTION */
        .StateMask = 0,                   /* both off: never throttle */
    };

    fn = (SetProcessInformationFn)(void *)GetProcAddress(
            GetModuleHandleA("kernel32.dll"), "SetProcessInformation");
    if (fn) {
        fn(GetCurrentProcess(), 4 /* ProcessPowerThrottling */, &st, sizeof(st));
    }
}

void os_setup_early_signal_handling(void)
{
    SetConsoleCtrlHandler(qemu_ctrl_handler, TRUE);
    os_disable_power_throttling();
    timeGetDevCaps(&mm_tc, sizeof(mm_tc));
    timeBeginPeriod(mm_tc.wPeriodMin);
    atexit(os_undo_timer_resolution);
}

void os_set_line_buffering(void)
{
    setbuf(stdout, NULL);
    setbuf(stderr, NULL);
}
