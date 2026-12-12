int avweb_start(const char *log_path);

int videomode_web_start(void) {
    return avweb_start("/data/videomode-web.log");
}
