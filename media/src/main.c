#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include "cubee_media.h"

static volatile sig_atomic_t cubee_stopping;
struct cubee_runtime {
    pthread_mutex_t mutex;
    int client;
    int probe;
    unsigned long frames, keys, bytes;
};
static void cubee_signal(int signal_number) { (void)signal_number; cubee_stopping = 1; }
static int64_t cubee_now_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) { return -1; }
    return (int64_t)ts.tv_sec*1000 + ts.tv_nsec/1000000;
}
static void cubee_put16(unsigned char *p, uint16_t value) { p[0]=(unsigned char)value; p[1]=(unsigned char)(value>>8); }
static void cubee_put32(unsigned char *p, uint32_t value) { for (unsigned i=0;i<4;i++) { p[i]=(unsigned char)(value>>(i*8)); } }
static void cubee_put64(unsigned char *p, uint64_t value) { for (unsigned i=0;i<8;i++) { p[i]=(unsigned char)(value>>(i*8)); } }
static int cubee_send(int fd, const unsigned char *data, size_t size, int64_t deadline)
{
    while (size && !cubee_stopping) {
        ssize_t n = send(fd, data, size, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (n > 0) { data += n; size -= (size_t)n; continue; }
        if (n < 0 && errno == EINTR) { continue; }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            int64_t left = deadline-cubee_now_ms();
            if (left <= 0) { return -ETIMEDOUT; }
            struct pollfd wait = {fd, POLLOUT, 0};
            if (poll(&wait, 1, (int)left) > 0 && (wait.revents & POLLOUT)) { continue; }
        }
        return -EPIPE;
    }
    return size ? -EPIPE : 0;
}
static int cubee_frame_ready(const struct cubee_frame *frame, void *opaque)
{
    struct cubee_runtime *run = opaque;
    if (!frame || frame->kind != CUBEE_FRAME_H264 || frame->payload_size == 0 || frame->payload_size > CUBEE_FRAME_MAX_PAYLOAD) { return -EINVAL; }
    int rc = pthread_mutex_lock(&run->mutex);
    if (rc) { return -rc; }
    run->frames++; run->bytes += frame->payload_size;
    if (frame->flags & CUBEE_FRAME_FLAG_KEYFRAME) { run->keys++; }
    int result = 0;
    if (!run->probe && run->client >= 0) {
        unsigned char header[CUBEE_FRAME_HEADER_SIZE] = {0};
        memcpy(header, "CIPC", 4); header[4]=CUBEE_FRAME_VERSION; header[5]=frame->kind;
        cubee_put16(header+6,frame->flags); cubee_put64(header+8,frame->timestamp_us);
        cubee_put32(header+16,frame->duration_us); cubee_put32(header+20,(uint32_t)frame->payload_size);
        cubee_put16(header+24,frame->width); cubee_put16(header+26,frame->height);
        int64_t deadline=cubee_now_ms()+80;
        result = cubee_send(run->client, header, sizeof(header), deadline);
        if (!result) { result = cubee_send(run->client, frame->payload, frame->payload_size, deadline); }
        if (result) { if (close(run->client) != 0) { perror("media client close"); } run->client=-1; }
    }
    rc=pthread_mutex_unlock(&run->mutex);
    return result ? result : -rc;
}
static int cubee_control(struct cubee_runtime *run, struct cubee_media_backend *backend)
{
    unsigned char header[CUBEE_FRAME_HEADER_SIZE];
    int result = 0;
    int rc=pthread_mutex_lock(&run->mutex);
    if (rc) { return -rc; }
    if (run->client >= 0) {
        ssize_t size=recv(run->client,header,sizeof(header),MSG_DONTWAIT | MSG_PEEK);
        if (size == (ssize_t)sizeof(header)) {
            size=recv(run->client,header,sizeof(header),MSG_DONTWAIT);
            unsigned char expected[CUBEE_FRAME_HEADER_SIZE] = {'C','I','P','C',CUBEE_FRAME_VERSION,CUBEE_FRAME_REQUEST_KEYFRAME};
            if (size != (ssize_t)sizeof(header) || memcmp(header,expected,sizeof(header))) { result=-EINVAL; }
            else { result=backend->request_keyframe(backend->context); }
        } else if (size == 0 || (size < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) { result=-EPIPE; }
        if (result) { if (close(run->client) != 0) { perror("media control close"); } run->client=-1; }
    }
    rc=pthread_mutex_unlock(&run->mutex);
    return result ? result : -rc;
}
int main(int argc, char **argv)
{
    struct cubee_media_backend backend={0};
    struct cubee_runtime run={0};
    struct cubee_media_options options;
    struct sigaction action;
    int listener=-1, result=1, socket_owned=0;
    const char *socket_path=NULL;
    unsigned long seconds=0;
    if (argc==4 && !strcmp(argv[1],"--probe")) {
        char *end;
        errno=0; seconds=strtoul(argv[3],&end,10);
        if (errno || *end || !seconds || seconds>30) { return 2; }
        run.probe=1;
        options.board_config_path=argv[2]; options.socket_path="/run/cubee-unused-camera-probe.sock";
    } else if (argc==3) { options.board_config_path=argv[1]; options.socket_path=argv[2]; socket_path=argv[2]; }
    else { fprintf(stderr,"usage: %s BOARD_CONFIG UNIX_SOCKET | --probe BOARD_CONFIG SECONDS\n",argv[0]); return 2; }
    run.client=-1;
    memset(&action,0,sizeof(action)); action.sa_handler=cubee_signal;
    if (sigemptyset(&action.sa_mask) || sigaction(SIGTERM,&action,NULL) || sigaction(SIGINT,&action,NULL)) { perror("media signals"); return 1; }
    int rc=pthread_mutex_init(&run.mutex,NULL);
    if (rc) { return 1; }
    rc=cubee_media_backend_open(&options,&backend);
    if (rc) { fprintf(stderr,"media backend open failed (%d)\n",rc); goto cleanup; }
    if (!run.probe) {
        struct sockaddr_un address={0};
        if (!socket_path || socket_path[0]!='/' || strlen(socket_path)>=sizeof(address.sun_path)) { goto cleanup; }
        address.sun_family=AF_UNIX; memcpy(address.sun_path,socket_path,strlen(socket_path)+1);
        listener=socket(AF_UNIX,SOCK_STREAM,0);
        if (listener<0 || fcntl(listener,F_SETFD,FD_CLOEXEC)<0) { perror("media socket"); goto cleanup; }
        mode_t old=umask(0077);
        rc=bind(listener,(struct sockaddr *)&address,sizeof(address));
        umask(old);
        if (rc) { perror("media bind (existing paths are not removed)"); goto cleanup; }
        socket_owned=1;
        if (listen(listener,1)) { perror("media listen"); goto cleanup; }
    }
    rc=backend.start(backend.context,cubee_frame_ready,&run);
    if (rc) { fprintf(stderr,"media start failed (%d)\n",rc); goto cleanup; }
    int64_t started=cubee_now_ms();
    if (started<0) { goto cleanup; }
    while (!cubee_stopping && (!run.probe || cubee_now_ms()-started<(int64_t)seconds*1000)) {
        struct pollfd wait={listener,POLLIN,0};
        rc=poll(&wait,listener>=0 ? 1 : 0,50);
        if (rc<0 && errno!=EINTR) { perror("media poll"); goto cleanup; }
        if (rc>0 && (wait.revents & POLLIN)) {
            int client=accept(listener,NULL,NULL);
            if (client<0) { if (errno==EINTR) { continue; } perror("media accept"); goto cleanup; }
            if (fcntl(client,F_SETFD,FD_CLOEXEC)<0) { close(client); goto cleanup; }
            if (pthread_mutex_lock(&run.mutex)) { close(client); goto cleanup; }
            if (run.client>=0) { close(client); }
            else { run.client=client; (void)backend.request_keyframe(backend.context); }
            if (pthread_mutex_unlock(&run.mutex)) { goto cleanup; }
        }
        if (!run.probe) { (void)cubee_control(&run,&backend); }
    }
    result=0;
cleanup:
    if (backend.context && backend.stop) { backend.stop(backend.context); }
    if (run.client>=0 && close(run.client)) { result=1; }
    if (listener>=0 && close(listener)) { result=1; }
    if (socket_owned && unlink(socket_path)) { result=1; }
    if (backend.context && backend.destroy) { backend.destroy(backend.context); }
    if (pthread_mutex_destroy(&run.mutex)) { result=1; }
    fprintf(stderr,"cubee media summary frames=%lu keyframes=%lu bytes=%lu\n",run.frames,run.keys,run.bytes);
    if (run.probe && (!run.frames || !run.keys)) { result=1; }
    return result;
}
