/*
 * Stand-ins for Apple's closed kernel extensions: just enough of each for the stock Darwin
 * user space to work on a machine without Apple hardware. The platform expert
 * (GenericARMPE) starts them once the registry is up.
 *
 *   MiniIOSurface.cpp              IOSurface: pixel buffers shared between processes
 *   MiniIOMobileFramebuffer.cpp    IOMobileFramebuffer: the display (the boot framebuffer)
 *   MiniAppleKeyStore.cpp          AppleKeyStore: the keybag of a device without a passcode
 *   MiniIONetworkStack.cpp         IONetworkStack: what configd's interface namer waits for
 *   MiniIOReport.cpp               IOReportHub: what libIOReport reads the drivers' reports through
 *
 * and one that stands in for nothing of Apple's:
 *   HakiosHostGPU.cpp              QEMU's memory shared with the host, for an app's Metal driver
 */
#ifndef _IOKIT_MINIDRIVERS_H
#define _IOKIT_MINIDRIVERS_H

#include <IOKit/IOService.h>

void MiniIOSurfaceStart(IOService * provider);
void MiniIOMobileFramebufferStart(IOService * provider);
void MiniAppleKeyStoreStart(void);
void MiniIONetworkStackStart(void);
void MiniFairPlayStart(void);
void MiniIOHIDResourceStart(void);
void MiniIOReportStart(void);
void HakiosHostGPUStart(void);
/* the first words of the screen in that memory, for the display (HakiosHostGPU.cpp); NULL: there is none */
volatile uint32_t * HakiosHostScreen(void);

#endif /* _IOKIT_MINIDRIVERS_H */
