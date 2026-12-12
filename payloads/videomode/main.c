/* videomode: fixes, web UI (9096) and avseld (9094) in one ELF. */
int videomode_run_fixes(void);
int videomode_web_start(void);

#define AVSELD_NO_MAIN
#define VIDEOMODE_BUILD
#include "../avsel/avseld.c"

int main(void) {
    /* Byepervisor prerequisite is enforced inside videomode_run_fixes()
       (this-boot XO-bit check on the ktext leaf, before any patching). */
    if (videomode_run_fixes() != 0) {
        notify_ps5("Video Mode: Byepervisor not detected. Run Byepervisor Reborn Loader first.");
        return 1;
    }
    videomode_web_start();
    {
        char ip[64] = "ps5";
        struct ifaddrs *ifa = 0, *it;
        if (getifaddrs(&ifa) == 0) {
            for (it = ifa; it; it = it->ifa_next) {
                struct sockaddr_in *sa;
                if (!it->ifa_addr || it->ifa_addr->sa_family != AF_INET) continue;
                sa = (struct sockaddr_in *)it->ifa_addr;
                if ((ntohl(sa->sin_addr.s_addr) & 0xff000000u) == 0x7f000000u) continue;
                if (inet_ntop(AF_INET, &sa->sin_addr, ip, sizeof ip)) break;
            }
            freeifaddrs(ifa);
        }
        char msg[128];
        snprintf(msg, sizeof msg, "Video Mode: http://%s:9096", ip);
        notify_ps5(msg);
    }
    return avseld_entry();
}
