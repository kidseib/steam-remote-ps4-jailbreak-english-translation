// Loader smoke test: libkernel + OpenOrbis C startup only, no C++ or network.
#include <stddef.h>
#include <stdint.h>
#include <fcntl.h>
#include <orbis/libkernel.h>
#ifndef STEAMLINK_BUILD_VERSION
#define STEAMLINK_BUILD_VERSION "unknown"
#endif

static void notify(const char* message) {
    OrbisNotificationRequest request = {0};
    request.type = NotificationRequest;
    request.targetId = -1;
    size_t i = 0;
    while (message[i] && i < sizeof(request.message) - 1) {
        request.message[i] = message[i];
        ++i;
    }
    sceKernelSendNotificationRequest(0, &request, sizeof(request), 0);
}

int main(void) {
    static const char marker[] = "SteamLink boot test " STEAMLINK_BUILD_VERSION ": main reached; no streaming or network attempted.\n";
    notify("SteamLink Boot Test " STEAMLINK_BUILD_VERSION ": The app started. Wait 10 seconds.");
    const int fd = sceKernelOpen("/data/steamlink-boot.log", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        sceKernelWrite(fd, marker, sizeof(marker)-1);
    } else {
        notify("SteamLink Boot Test: The app started but could not write to /data/steamlink-boot.log");
    }
    sceKernelUsleep(10 * 1000000);
    static const char completed[] = "ten-second wait finished; staying alive for manual close.\n";
    if (fd >= 0) sceKernelWrite(fd, completed, sizeof(completed)-1);
    notify("SteamLink Boot Test " STEAMLINK_BUILD_VERSION ": Boot test complete. Close the app from the PS4 menu.");
    // Bounded log heartbeats prove the guest keeps executing after the wait.
    // Close the log after ten heartbeats; leave the application idle, not spinning.
    for (unsigned i = 0; i < 10; ++i) {
        sceKernelUsleep(1000000);
        static const char heartbeat[] = "alive after wait\n";
        if (fd >= 0) sceKernelWrite(fd, heartbeat, sizeof(heartbeat)-1);
    }
    if (fd >= 0) sceKernelClose(fd);
    // Returning from main invokes CRT/libkernel exit, which is the path under
    // investigation. The console user closes this diagnostic via the PS4 menu.
    for (;;) sceKernelUsleep(1000000);
}
