#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

/* One public build artifact only. Never send credentials or media here.
 * The caller must verify SHA-256 after this receiver has exited, before execution.
 */
static int cubee_number(const char *text, unsigned long max, unsigned long *value)
{
    char *end;
    if (*text < '0' || *text > '9') { return -1; }
    errno = 0;
    *value = strtoul(text, &end, 10);
    return errno || *end || *value == 0 || *value > max ? -1 : 0;
}

int main(int argc, char **argv)
{
    struct sockaddr_in local = {0}, allowed = {0}, remote;
    struct timeval timeout = {3, 0};
    unsigned char buffer[16384];
    unsigned long port, size, total = 0;
    int listener = -1, connection = -1, output = -1, result = 1;
    int reuse = 1;
    if (argc != 6 || cubee_number(argv[2], 65535, &port) != 0 ||
        cubee_number(argv[5], 64 * 1024 * 1024, &size) != 0 ||
        inet_pton(AF_INET, argv[1], &local.sin_addr) != 1 ||
        local.sin_addr.s_addr == INADDR_ANY ||
        inet_pton(AF_INET, argv[3], &allowed.sin_addr) != 1 || argv[4][0] != '/') {
        fprintf(stderr, "usage: %s BIND_IP PORT ALLOWED_PEER_IP NEW_ABSOLUTE_FILE BYTES\n", argv[0]);
        return 2;
    }
    alarm(45);
    local.sin_family = AF_INET;
    local.sin_port = htons((unsigned short)port);
    listener = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (listener < 0 || setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) != 0 ||
        bind(listener, (struct sockaddr *)&local, sizeof(local)) != 0 || listen(listener, 1) != 0) {
        perror("artifact listen");
        goto cleanup;
    }
    printf("ready public_artifact_only=1 bytes=%lu\n", size);
    fflush(stdout);
    for (;;) {
        struct pollfd poller = {listener, POLLIN, 0};
        socklen_t length = sizeof(remote);
        if (poll(&poller, 1, 20000) <= 0) { goto cleanup; }
        connection = accept4(listener, (struct sockaddr *)&remote, &length, SOCK_CLOEXEC);
        if (connection < 0) { if (errno == EINTR) { continue; } goto cleanup; }
        if (remote.sin_addr.s_addr == allowed.sin_addr.s_addr) { break; }
        if (close(connection) != 0) { goto cleanup; }
        connection = -1;
    }
    if (close(listener) != 0) { listener = -1; goto cleanup; }
    listener = -1;
    if (setsockopt(connection, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0) { goto cleanup; }
    output = open(argv[4], O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (output < 0) { perror("artifact create"); goto cleanup; }
    while (total < size) {
        size_t wanted = size-total > sizeof(buffer) ? sizeof(buffer) : size-total;
        ssize_t count = read(connection, buffer, wanted);
        if (count < 0 && errno == EINTR) { continue; }
        if (count <= 0) { fprintf(stderr, "artifact incomplete\n"); goto cleanup; }
        ssize_t written = 0;
        while (written < count) {
            ssize_t part = write(output, buffer+written, (size_t)(count-written));
            if (part < 0 && errno == EINTR) { continue; }
            if (part <= 0) { perror("artifact write"); goto cleanup; }
            written += part;
        }
        total += (unsigned long)count;
    }
    if (fsync(output) != 0) { perror("artifact fsync"); goto cleanup; }
    printf("received bytes=%lu verify_sha256_before_use=1\n", total);
    result = 0;
cleanup:
    if (output >= 0 && close(output) != 0) { result = 1; }
    if (connection >= 0 && close(connection) != 0) { result = 1; }
    if (listener >= 0 && close(listener) != 0) { result = 1; }
    return result;
}
