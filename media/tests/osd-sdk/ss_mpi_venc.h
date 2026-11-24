// 主机 OSD 测试只需要查询 VENC 输出尺寸的接口。
// 此处只保留执行器读取的字段，目标板仍使用配套 SDK。
#ifndef CUBEE_TEST_VENC_H
#define CUBEE_TEST_VENC_H

#include <stdint.h>

typedef int32_t td_s32;

// pic_width 和 pic_height 是编码输出宽高，单位为像素。
typedef struct {
    struct {
        unsigned pic_width, pic_height;
    } venc_attr;
} ot_venc_chn_attr;

// 测试提供指定尺寸，生产代码的成功与失败检查保持不变。
int ss_mpi_venc_get_chn_attr(int channel, ot_venc_chn_attr *attr);

#endif
