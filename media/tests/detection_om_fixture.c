// 独立的板端回归复用正式模型加载、候选筛选、NMS 与坐标编码。
// 本文件仅编进显式测试目标，生产控制端点没有注入测试帧的入口。
#include "../src/detection_hi3516.c"

// 从验过摘要的合成 BGR 张量读取一帧，按平面平移模拟已知运动。
// 不访问摄像头、不打开录像目录，输出只包含与正式 CCP1 相同的元数据。
static int cubee_fixture_frame(struct cubee_detector *s, FILE *input, FILE *output, unsigned image,
                               unsigned shift, unsigned step)
{
    const size_t bytes = 640 * 640 * 3; // 三平面 uint8 BGR，一帧恰好对应模型的第一个输入。
    unsigned char *bgr = s->mem[0]; // 复用模型槽，不在板端另外分配整帧副本。
    if (fseek(input, (long)(image * bytes), SEEK_SET) || fread(bgr, 1, bytes, input) != bytes) // 固定长度使截断输入直接令验证失败。
        return -EIO;
    // 在模型平面上平移，仅覆盖测试用原始张量，不修改磁盘上的固定样本。
    for (unsigned row = 0; row < 640 * 3 && shift; row++) {
        unsigned char *p = bgr + 640 * row; // 按平面逐行移动，禁止把上一行尾部拷入下一行。
        memmove(p + shift, p, 640 - shift); // 源与目的在同一平面相交，必须支持重叠复制。
        memset(p, 114, shift);              // 移出边缘后填模型使用的灰值。
    }
    if (svp_acl_mdl_execute(s->id, s->sets[0], s->sets[1])) // 执行厂家 OM，输出未经录制或预计算。
        return -EIO;
    unsigned char wire[12 + 32 * 9] = {1}; // 保留字节先清零，后处理只写实有的框。
    size_t used = 0; // 有效载荷长度由正式后处理填写。
    // 测试时钟与现场时钟隔离。首五次固定 3 fps，Go 端据此断言越线的秒数。
    uint64_t pts =
        10000000ULL + 200000 + step * 333333ULL; // 人为时钟起点可与测试录像锚点做精确减法。
    for (unsigned i = 0; i < 8; i++)
        wire[4 + i] = (unsigned char)(pts >> (8 * i)); // 按与实时 CCP1 相同的字节序编码人工时钟。
    int rc = cubee_detections(s->mem[3], wire,
                              &used); // 与在线媒体进程使用同一个候选筛选与坐标反变换入口。
    if (rc || fwrite(wire, 1, used, output) != used) // 任一异常使整套样本作废，测试不能采信成功前缀。
        return -EIO;
    return 0;
}

int main(int argc, char **argv)
{
    // 调用者在已结束的测试目录内给出合成输入和新输出，拒绝覆盖任何既有对象。
    if (argc != 3) // 只允许测试指定合成张量文件和新元数据文件。
        return 2;
    FILE *input = fopen(argv[1], "rb"); // 源文件始终以只读方式打开。
    if (!input)
        return 2;
    FILE *output = fopen(argv[2], "wbx"); // 以排他新建写入结果，重跑不能覆盖未归档的数据。
    if (!output) {
        fclose(input);
        return 2;
    }
    struct cubee_detector *s = calloc(1, sizeof(*s)); // 零初始化使任意阶段失败都可走统一回收入口。
    int rc = s ? cubee_model_open(s) : -ENOMEM; // 这里仅打开模型资源，整项测试不启用 VPSS。
    // 场景一内含人与车。32 像素位移小于两帧关联上限，最后保持位置检查去重。
    const unsigned shifts[] = {0, 32, 64, 96,
                               96}; // 末两次位置相同，用于验证持续在区域内不会制造第二次进入。
    for (unsigned i = 0; i < 5 && !rc; i++) // 前五次来自相同场景，因而可以验证连续目标身份。
        rc = cubee_fixture_frame(s, input, output, 0, shifts[i], i);
    // 再跑六张原始合成图，用同一后处理核对人、车辆及猫狗的产品映射。
    for (unsigned i = 0; i < 6 && !rc; i++) // 六张原始图逐类核对，彼此不构成录像轨迹。
        rc = cubee_fixture_frame(s, input, output, i, 0, 5 + i);
    if (cubee_detector_close(&s)) // 即使只跑了部分用例也归还已取得的设备内存。
        rc = -EIO;
    if (fclose(output)) // 最后的缓冲写失败也会使整个阳性验证失败。
        rc = -EIO;
    if (fclose(input)) // 关闭流的错误也反映到测试退出状态。
        rc = -EIO;
    fprintf(stderr, "synthetic_npu_frames=%u result=%d\n", rc ? 0U : 11U, rc);
    return rc ? 1 : 0; // 测试脚本必须同时检查状态码和实际元数据。
}
