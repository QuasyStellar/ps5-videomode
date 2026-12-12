/* videomode: fixes, web UI (9096) and avseld (9094) in one ELF. */
void videomode_run_fixes(void);
int videomode_web_start(void);

#define AVSELD_NO_MAIN
#define VIDEOMODE_BUILD
#include "../avsel/avseld.c"

int main(void) {
    videomode_run_fixes();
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
