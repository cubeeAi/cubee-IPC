// 主机测试窄替身，只声明 device_osd 实际访问的 Region 字段。
// 不模拟 SDK 二进制 ABI；ARM 编译仍读取厂家原版头文件。
// 替身不打开硬件、设备节点或网络，不能据此宣称真实成像通过。
#ifndef CUBEE_TEST_REGION_H
#define CUBEE_TEST_REGION_H
#include <stdint.h>
// 常量只用于断言生产调用选择了预期格式与视频模块。
#define TD_SUCCESS 0
#define TD_TRUE 1
#define OT_RGN_OVERLAY 0
#define OT_PIXEL_FORMAT_ARGB_CLUT4 44
#define OT_ID_VENC 8
// 模块、设备与通道分别核对，防止测试只检查 Region 数量。
typedef struct { int mod_id, dev_id, chn_id; } ot_mpp_chn;
// 偶数尺寸和坐标约束由测试入口再次断言。
typedef struct { unsigned width, height; } ot_size;
typedef struct { int x, y; } ot_point;
// 调色板保留真实接口的十六个 ARGB 项，第一项必须透明。
typedef struct {
    // pixel_format 在创建和位图提交时必须一致，不能混用 CLUT2。
    int pixel_format;
    ot_size size;
    // 双缓冲数值由生产代码选择，测试只验证已发布布局。
    unsigned canvas_num;
    uint32_t clut[16];
} cubee_test_overlay;
// 联合体只保留执行器消费的分支，不提供多余虚拟硬件能力。
typedef struct {
    // type 仅接受 OVERLAY，测试不假装支持其他 Region 能力。
    int type;
    union { cubee_test_overlay overlay; } attr;
} ot_rgn_attr;
// attach 的位置、图层和透明度会被测试逐项检查。
typedef struct {
    // point 以编码分辨率的绝对像素表示，不是浏览器 CSS 坐标。
    ot_point point;
    unsigned fg_alpha, bg_alpha, layer;
} cubee_test_channel;
typedef struct {
    // is_show 必须在首次绑定时明确开启，隐藏通过解绑/销毁实现。
    int is_show, type;
    union { cubee_test_channel overlay_chn; } attr;
} ot_rgn_chn_attr;
// 位图同步借用，测试立即复制，以检查字形和品牌是否实际变化。
typedef struct {
    int pixel_format;
    // 宽高决定复制长度；生产固定尺寸不能被请求载荷改变。
    unsigned width, height;
    // 指针同步借用，测试立即复制，不接管也不释放生产内存。
    void *data;
} ot_bmp;
// 五个入口由测试文件实现，故障按操作与 Region 单次注入。
// 返回值保持 SDK 零成功、非零失败的语义，具体模拟错误不冒充真实硬件码。
int ss_mpi_rgn_create(unsigned id, const ot_rgn_attr *attr);
int ss_mpi_rgn_destroy(unsigned id);
int ss_mpi_rgn_set_bmp(unsigned id, const ot_bmp *bmp);
int ss_mpi_rgn_attach_to_chn(unsigned id, const ot_mpp_chn *channel, const ot_rgn_chn_attr *attr);
int ss_mpi_rgn_detach_from_chn(unsigned id, const ot_mpp_chn *channel);
#endif
