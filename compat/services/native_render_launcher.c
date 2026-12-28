// Retain the init-assigned native identity; silence debug logs by default and enable Mesa shader cache.
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
int main(void)
{
    int debug_mode = (access("/data/local/tmp/sheng-render-debug", F_OK) == 0);
    int fd;
    if (debug_mode) {
        fd = open("/data/local/tmp/sheng-render-stderr.txt", O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd < 0) fd = open("/dev/null", O_WRONLY | O_CLOEXEC);
    } else {
        fd = open("/dev/null", O_WRONLY | O_CLOEXEC);
    }
    if (fd >= 0) {
        (void)dup2(fd, STDOUT_FILENO);
        (void)dup2(fd, STDERR_FILENO);
        if (fd > STDERR_FILENO) close(fd);
    }
    if (debug_mode) {
        setenv("MESA_LOG_FILE", "/data/local/tmp/sheng-mesa.txt", 1);
        setenv("MESA_LOG_LEVEL", "info", 1);
        dprintf(STDERR_FILENO, "RENDER_NATIVE_LAUNCH debug=1 uid=%d gid=%d\n", getuid(), getgid());
    } else {
        unsetenv("MESA_LOG_FILE");
        unsetenv("MESA_LOG_LEVEL");
    }
    setenv("MESA_SHADER_CACHE_DISABLE", "false", 1);
    setenv("MESA_SHADER_CACHE_DIR", "/data/local/tmp/mesa_shader_cache", 1);
    setenv("MESA_SHADER_CACHE_MAX_SIZE", "256M", 1);
    setenv("XDG_CACHE_HOME", "/data/local/tmp/mesa_shader_cache", 1);
    setenv("MESA_GLTHREAD", "true", 1);
    execl("/system/bin/render_service", "render_service", (char *)0);
    perror("render exec");
    return 4;
}
