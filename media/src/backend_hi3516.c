#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <poll.h>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cubee_media.h"
#include "sample_comm.h"
#include "ot_buffer.h"

#define CUBEE_AU_CAPACITY (512U * 1024U)
#define CUBEE_PACK_LIMIT 64U

struct cubee_hi3516 {
    sample_vi_cfg vi;
    atomic_bool running;
    atomic_bool want_idr;
    pthread_t thread;
    int threaded;
    int vb, sys, vi_started, vpss, vpss_started, venc, venc_started, bound_vi, bound_venc;
    int stream_fd;
    int lock_fd;
    unsigned char *access_unit;
    ot_venc_pack packs[CUBEE_PACK_LIMIT];
    cubee_frame_callback callback;
    void *user;
};

static int cubee_board_config(const char *path)
{
    char data[4097], *save = NULL, *line;
    unsigned seen = 0;
    FILE *file = fopen(path, "rb");
    if (!file) { return -errno; }
    size_t n = fread(data, 1, sizeof(data)-1, file);
    int invalid = ferror(file) || (n == sizeof(data)-1 && fgetc(file) != EOF) || memchr(data, 0, n) != NULL;
    if (fclose(file) != 0) { invalid = 1; }
    if (invalid) { return -EINVAL; }
    data[n] = 0;
    for (line = strtok_r(data, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        unsigned bit = 0;
        size_t length = strlen(line);
        if (length && line[length-1] == '\r') { line[--length] = 0; }
        if (!length || line[0] == '#') { continue; }
        if (!strcmp(line, "board=itop-hi3516cv610-sc4336p")) { bit = 1; }
        if (!strcmp(line, "sensor_mode=1080p30")) { bit = 2; }
        if (!strcmp(line, "video=1280x720@15-h264")) { bit = 4; }
        if (!bit || (seen & bit)) { return -EINVAL; }
        seen |= bit;
    }
    return seen == 7 ? 0 : -EINVAL;
}

static int cubee_sdk_error(const char *stage, td_s32 code)
{
    fprintf(stderr, "cubee media SDK stage=%s error=0x%08x\n", stage, (unsigned)code);
    return -EIO;
}

static void cubee_stop(void *opaque)
{
    struct cubee_hi3516 *state = opaque;
    atomic_store(&state->running, 0);
    if (state->threaded) {
        int result = pthread_join(state->thread, NULL);
        if (result) { fprintf(stderr, "cubee media join error=%d\n", result); }
        state->threaded = 0;
    }
}

static void cubee_destroy(void *opaque)
{
    struct cubee_hi3516 *s = opaque;
    ot_mpp_chn vi = {OT_ID_VI, 0, 0}, vpss = {OT_ID_VPSS, 0, 0}, venc = {OT_ID_VENC, 0, 0};
    cubee_stop(s);
#define CUBEE_CLEAN(call) do { td_s32 rc = (call); if (rc != TD_SUCCESS) { cubee_sdk_error(#call, rc); } } while (0)
    if (s->bound_venc) { CUBEE_CLEAN(ss_mpi_sys_unbind(&vpss, &venc)); }
    if (s->venc_started) { CUBEE_CLEAN(ss_mpi_venc_stop_chn(0)); }
    /* get_fd is borrowed from MPI; channel destruction/process exit owns it. */
    if (s->venc) { CUBEE_CLEAN(ss_mpi_venc_destroy_chn(0)); }
    if (s->bound_vi) { CUBEE_CLEAN(ss_mpi_sys_unbind(&vi, &vpss)); }
    if (s->vpss_started) { CUBEE_CLEAN(ss_mpi_vpss_stop_grp(0)); }
    if (s->vpss) { CUBEE_CLEAN(ss_mpi_vpss_disable_chn(0, 0)); CUBEE_CLEAN(ss_mpi_vpss_destroy_grp(0)); }
    if (s->vi_started) { sample_comm_vi_stop_vi(&s->vi); }
    if (s->sys) { CUBEE_CLEAN(ss_mpi_sys_exit()); }
    if (s->vb) { CUBEE_CLEAN(ss_mpi_vb_exit()); }
#undef CUBEE_CLEAN
    if (s->lock_fd >= 0 && close(s->lock_fd) != 0) { perror("media lock close"); }
    free(s->access_unit);
    free(s);
}

static unsigned cubee_nal_flags(const unsigned char *data, size_t size)
{
    unsigned flags = 0;
    for (size_t i = 0; i+3 < size; i++) {
        size_t prefix = 0;
        if (data[i] == 0 && data[i+1] == 0 && data[i+2] == 1) { prefix = 3; }
        else if (i+4 < size && data[i] == 0 && data[i+1] == 0 && data[i+2] == 0 && data[i+3] == 1) { prefix = 4; }
        if (prefix && i+prefix < size) {
            unsigned type = data[i+prefix] & 31U;
            if (type == 5) { flags |= 1; }
            if (type == 7) { flags |= 2; }
            if (type == 8) { flags |= 4; }
            i += prefix-1;
        }
    }
    return flags;
}

static void *cubee_capture(void *opaque)
{
    struct cubee_hi3516 *s = opaque;
    unsigned long frames = 0, drops = 0;
    int need_keyframe = 1;
    while (atomic_load(&s->running)) {
        if (atomic_exchange(&s->want_idr, 0)) {
            td_s32 rc = ss_mpi_venc_request_idr(0, TD_TRUE);
            if (rc != TD_SUCCESS) { cubee_sdk_error("request_idr", rc); }
        }
        struct pollfd poller = {s->stream_fd, POLLIN, 0};
        int ready = poll(&poller, 1, 100);
        if (ready < 0) { if (errno == EINTR) { continue; } break; }
        if (!ready) { continue; }
        if (!(poller.revents & POLLIN)) { break; }
        ot_venc_chn_status status = {0};
        td_s32 rc = ss_mpi_venc_query_status(0, &status);
        if (rc != TD_SUCCESS) { cubee_sdk_error("query_status", rc); break; }
        if (!status.cur_packs) { continue; }
        if (status.cur_packs > CUBEE_PACK_LIMIT) { fprintf(stderr, "cubee media pack count exceeds capacity\n"); break; }
        ot_venc_stream stream = {0};
        stream.pack = s->packs;
        stream.pack_cnt = status.cur_packs;
        rc = ss_mpi_venc_get_stream(0, &stream, 100);
        if (rc != TD_SUCCESS) { cubee_sdk_error("get_stream", rc); continue; }
        size_t used = 0;
        int invalid = stream.pack_cnt == 0 || stream.pack_cnt > CUBEE_PACK_LIMIT;
        td_u64 pts = invalid ? 0 : s->packs[0].pts;
        for (td_u32 i = 0; !invalid && i < stream.pack_cnt; i++) {
            ot_venc_pack *pack = &s->packs[i];
            if (!pack->addr || pack->offset > pack->len || pack->len-pack->offset > CUBEE_AU_CAPACITY-used) { invalid = 1; break; }
            size_t bytes = pack->len-pack->offset;
            memcpy(s->access_unit+used, pack->addr+pack->offset, bytes);
            used += bytes;
        }
        if (!invalid && !s->packs[stream.pack_cnt-1].is_frame_end) { invalid = 1; }
        rc = ss_mpi_venc_release_stream(0, &stream);
        if (rc != TD_SUCCESS) { cubee_sdk_error("release_stream", rc); break; }
        unsigned flags = invalid ? 0 : cubee_nal_flags(s->access_unit, used);
        if (invalid || !used || (need_keyframe && flags != 7)) {
            drops++;
            if (invalid) { need_keyframe = 1; atomic_store(&s->want_idr, 1); }
            continue;
        }
        if (flags == 7) { need_keyframe = 0; }
        struct cubee_frame frame = {0};
        frame.kind = CUBEE_FRAME_H264;
        frame.flags = (flags & 1) ? CUBEE_FRAME_FLAG_KEYFRAME : 0;
        frame.timestamp_us = pts;
        frame.duration_us = 1000000U/15U;
        frame.width = 1280; frame.height = 720;
        frame.payload = s->access_unit; frame.payload_size = used;
        if (s->callback(&frame, s->user) != 0) { need_keyframe = 1; atomic_store(&s->want_idr, 1); drops++; }
        else {
            frames++;
            if (frames == 1) { fprintf(stderr, "cubee media first AnnexB AU bytes=%zu pts_us=%llu idr_sps_pps=%u\n", used, (unsigned long long)pts, flags == 7); }
        }
    }
    fprintf(stderr, "cubee media capture stopped frames=%lu drops=%lu\n", frames, drops);
    atomic_store(&s->running, 0);
    return NULL;
}

static int cubee_start(void *opaque, cubee_frame_callback callback, void *user)
{
    struct cubee_hi3516 *s = opaque;
    if (!callback || s->threaded) { return -EINVAL; }
    s->callback = callback; s->user = user;
    atomic_store(&s->running, 1); atomic_store(&s->want_idr, 1);
    int rc = pthread_create(&s->thread, NULL, cubee_capture, s);
    if (rc) { atomic_store(&s->running, 0); return -rc; }
    s->threaded = 1;
    return 0;
}

static int cubee_keyframe(void *opaque)
{
    struct cubee_hi3516 *s = opaque;
    if (!atomic_load(&s->running)) { return -EPIPE; }
    atomic_store(&s->want_idr, 1);
    return 0;
}

static int cubee_audio_unavailable(void *opaque, const struct cubee_frame *frame)
{
    (void)opaque; (void)frame;
    return -ENOSYS;
}

int cubee_media_backend_open(const struct cubee_media_options *options, struct cubee_media_backend *backend)
{
    if (!options || !backend || !options->board_config_path || !options->socket_path) { return -EINVAL; }
    memset(backend, 0, sizeof(*backend));
    int result = cubee_board_config(options->board_config_path);
    if (result) { return result; }
    ot_mpp_version version = {0};
    td_s32 rc = ss_mpi_sys_get_version(&version);
    if (rc != TD_SUCCESS) { return cubee_sdk_error("version", rc); }
    if (!strstr(version.version, "HI3516CV610_MPP_V1.0.2.0 B051")) { return -ENOTSUP; }
    struct cubee_hi3516 *s = calloc(1, sizeof(*s));
    if (!s) { return -ENOMEM; }
    s->stream_fd = -1; s->lock_fd = -1;
    atomic_init(&s->running, 0); atomic_init(&s->want_idr, 0);
    s->lock_fd = open("/run/cubee-media.lock", O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (s->lock_fd < 0 || flock(s->lock_fd, LOCK_EX | LOCK_NB) != 0) { cubee_destroy(s); return -EBUSY; }
    s->access_unit = malloc(CUBEE_AU_CAPACITY);
    if (!s->access_unit) { cubee_destroy(s); return -ENOMEM; }
    ot_vb_cfg vb = {0};
    vb.max_pool_cnt = 16;
    ot_pic_buf_attr raw = {0}, yuv = {0};
    raw.width = 1920; raw.height = 1080; raw.pixel_format = OT_PIXEL_FORMAT_RGB_BAYER_16BPP;
    raw.bit_width = OT_DATA_BIT_WIDTH_16; raw.compress_mode = OT_COMPRESS_MODE_NONE;
    yuv.width = 1920; yuv.height = 1080; yuv.pixel_format = OT_PIXEL_FORMAT_YVU_SEMIPLANAR_420;
    yuv.bit_width = OT_DATA_BIT_WIDTH_8; yuv.compress_mode = OT_COMPRESS_MODE_NONE;
    vb.common_pool[0].blk_size = ot_common_get_pic_buf_size(&raw); vb.common_pool[0].blk_cnt = 3;
    vb.common_pool[1].blk_size = ot_common_get_pic_buf_size(&yuv); vb.common_pool[1].blk_cnt = 4;
    yuv.width = 1280; yuv.height = 720;
    vb.common_pool[2].blk_size = ot_common_get_pic_buf_size(&yuv); vb.common_pool[2].blk_cnt = 4;
#define CUBEE_CALL(stage, call) do { rc = (call); if (rc != TD_SUCCESS) { result = cubee_sdk_error(stage, rc); goto fail; } } while (0)
    /* Do not call the sample's unconditional SYS/VB reset: an existing owner
     * must cause set_cfg/init to fail instead of being silently dismantled. */
    CUBEE_CALL("vb_set_cfg", ss_mpi_vb_set_cfg(&vb));
    CUBEE_CALL("vb_init", ss_mpi_vb_init()); s->vb = 1;
    CUBEE_CALL("sys_init", ss_mpi_sys_init()); s->sys = 1;
    CUBEE_CALL("vi_vpss_mode", sample_comm_vi_set_vi_vpss_mode(OT_VI_OFFLINE_VPSS_OFFLINE, OT_VI_AIISP_MODE_DEFAULT));
    sample_comm_vi_get_default_vi_cfg(SC4336P_MIPI_2M_30FPS_10BIT, &s->vi);
    CUBEE_CALL("vi_start", sample_comm_vi_start_vi(&s->vi)); s->vi_started = 1;
    ot_vpss_grp_attr group = {0};
    group.max_width = 1920; group.max_height = 1080;
    group.pixel_format = OT_PIXEL_FORMAT_YVU_SEMIPLANAR_420;
    group.dynamic_range = OT_DYNAMIC_RANGE_SDR8;
    group.dei_mode = OT_VPSS_DEI_MODE_OFF;
    group.frame_rate.src_frame_rate = -1; group.frame_rate.dst_frame_rate = -1;
    CUBEE_CALL("vpss_create", ss_mpi_vpss_create_grp(0, &group)); s->vpss = 1;
    ot_vpss_chn_attr channel = {0};
    channel.width = 1280; channel.height = 720; channel.depth = 0;
    channel.chn_mode = OT_VPSS_CHN_MODE_USER; channel.video_format = OT_VIDEO_FORMAT_LINEAR;
    channel.dynamic_range = OT_DYNAMIC_RANGE_SDR8; channel.pixel_format = OT_PIXEL_FORMAT_YVU_SEMIPLANAR_420;
    channel.compress_mode = OT_COMPRESS_MODE_NONE; channel.frame_rate.src_frame_rate = 30; channel.frame_rate.dst_frame_rate = 15;
    CUBEE_CALL("vpss_chn_attr", ss_mpi_vpss_set_chn_attr(0, 0, &channel));
    CUBEE_CALL("vpss_enable", ss_mpi_vpss_enable_chn(0, 0));
    CUBEE_CALL("vpss_start", ss_mpi_vpss_start_grp(0)); s->vpss_started = 1;
    ot_venc_chn_attr encoder = {0};
    encoder.venc_attr.type = OT_PT_H264; encoder.venc_attr.max_pic_width = 1280; encoder.venc_attr.max_pic_height = 720;
    encoder.venc_attr.pic_width = 1280; encoder.venc_attr.pic_height = 720;
    encoder.venc_attr.buf_size = 1024 * 1024; encoder.venc_attr.profile = 0; encoder.venc_attr.is_by_frame = TD_TRUE;
    encoder.venc_attr.h264_attr.frame_buf_ratio = SAMPLE_FRAME_BUF_RATIO_DEFAULT;
    encoder.rc_attr.rc_mode = OT_VENC_RC_MODE_H264_CBR;
    encoder.rc_attr.h264_cbr.gop = 30; encoder.rc_attr.h264_cbr.stats_time = 1;
    encoder.rc_attr.h264_cbr.src_frame_rate = 15; encoder.rc_attr.h264_cbr.dst_frame_rate = 15; encoder.rc_attr.h264_cbr.bit_rate = 1200;
    encoder.gop_attr.gop_mode = OT_VENC_GOP_MODE_NORMAL_P; encoder.gop_attr.normal_p.ip_qp_delta = 2;
    CUBEE_CALL("venc_create", ss_mpi_venc_create_chn(0, &encoder)); s->venc = 1;
    ot_venc_start_param start = {.recv_pic_num = -1};
    CUBEE_CALL("venc_start", ss_mpi_venc_start_chn(0, &start)); s->venc_started = 1;
    ot_mpp_chn vi = {OT_ID_VI, 0, 0}, vpss = {OT_ID_VPSS, 0, 0}, venc = {OT_ID_VENC, 0, 0};
    CUBEE_CALL("bind_vi", ss_mpi_sys_bind(&vi, &vpss)); s->bound_vi = 1;
    CUBEE_CALL("bind_venc", ss_mpi_sys_bind(&vpss, &venc)); s->bound_venc = 1;
    s->stream_fd = ss_mpi_venc_get_fd(0);
    if (s->stream_fd < 0) { result = cubee_sdk_error("venc_fd", s->stream_fd); goto fail; }
#undef CUBEE_CALL
    backend->context = s; backend->start = cubee_start; backend->stop = cubee_stop;
    backend->destroy = cubee_destroy; backend->request_keyframe = cubee_keyframe; backend->play_opus = cubee_audio_unavailable;
    return 0;
fail:
    cubee_destroy(s);
    return result;
}
