#!/usr/bin/env python3
# 开发机离线生成 OSD 字模与品牌位图，设备不执行本脚本。
# SVG 保留用户原件；只在内存副本中选定原文件列出的 DejaVu Sans。
# 输出只写调用者指定的构建目录，不修改源码、SDK 或设备文件。
# librsvg、Cairo 和字体都按已核对版本固定，版本漂移必须明确失败。
# 字体只用于构建，固件包含派生字模及原版许可，不分发字体文件。
# 时间示例不会烧进固件；仅逐个生成受限时间字符，运行时重新组合。
# 调色板第一项完全透明，其他项保留白字、黑描边和青蓝图形。
# CLUT4 每字节两个像素，低四位是左像素，与配套 SDK 一致。
# 量化按预乘 RGBA 比较，透明边缘不会被当成黑色实底。
# 生成数组尺寸固定，不受网络命令或任意 SVG 文件路径控制。
# 原始 SVG 的根视口与两个 Region 锚点必须仍符合当前 720p 板型。
# 修改版式时应一起调整此生成器及消费端尺寸，再重新验收。
# 字体配置在加载渲染库之前指定，构建进程退出后不会污染用户字体环境。
# 派生素材只含允许的数字、标点和 AM/PM，SVG 示例不是产品固定时间。
# 相同脚本供主机验证和 ARM 构建使用，避免两套导出器产生不同位图。
import argparse
import copy
import ctypes as C
import ctypes.util
import hashlib
import sys
import math
import os
import xml.etree.ElementTree as ET
from pathlib import Path

# 依赖固定于当前开发环境，构建不自动下载或安装任何组件。
# 字体摘要包含常规与粗体，避免字重匹配改变品牌外观。
FONTS = {
    "DejaVuSans.ttf": "b4c632e3cdf9acc7f28758fb5a323c8524d7fc6660d46904d9b6cbe2809c419c",
    "DejaVuSans-Bold.ttf": "e1d733afbbfce842a1b43dced0c9885a76a4e67290dc7e690c4e9b76ebfc7d23",
}
# 黑色描边保留多个透明度；白色和品牌边缘也保留抗锯齿级别。
# 每个调色板项为 SDK 所用的 ARGB 整数，不能直接复制主机像素字节。
PALETTE = [0, 0xB8000000, 0xFFFFFFFF, 0xFF45DFE7, 0xFF3670F7,
           0x40000000, 0x80000000, 0xA8000000, 0xE0000000,
           0x40FFFFFF, 0x80FFFFFF, 0xC0FFFFFF,
           0x8045DFE7, 0xC045DFE7, 0x803670F7, 0xC03670F7]
CHARS = "0123456789-: APM"
NS = "{http://www.w3.org/2000/svg}"


# API 的 ctypes 签名必须显式声明，避免 64 位指针被默认 int 截断。
# 这里只加载本机已安装的公开库，不从 SVG 或环境消息构造库路径。
def bind(lib, name, result, *args):
    fn = getattr(lib, name)
    fn.restype, fn.argtypes = result, list(args)
    return fn


# Renderer 独占 Cairo/GLib 对象；每张图在 finally 中逆序释放。
# 源图像字节在句柄创建期间同步借用，返回像素是独立 bytes。
class Renderer:
    def __init__(self):
        # ctypes 只解析固定 soname；找不到库时由构建失败暴露环境缺失。
        # 不根据媒体输入下载渲染器，也不把动态库链接到 ARM 产物。
        self.rsvg = C.CDLL(ctypes.util.find_library("rsvg-2") or "librsvg-2.so.2")
        self.cairo = C.CDLL(ctypes.util.find_library("cairo") or "libcairo.so.2")
        self.gobj = C.CDLL(ctypes.util.find_library("gobject-2.0") or "libgobject-2.0.so.0")
        self.glib = C.CDLL(ctypes.util.find_library("glib-2.0") or "libglib-2.0.so.0")
        version = tuple(C.c_uint.in_dll(self.rsvg, "rsvg_" + x + "_version").value
                        for x in ("major", "minor", "micro"))
        # 相同 SVG 不能在未经核对的新渲染器上静默改变轮廓或字形。
        if version != (2, 61, 3):
            raise RuntimeError("OSD requires librsvg 2.61.3")
        # Cairo 的像素结果影响抗锯齿，不能只固定 librsvg 而忽略此版本。
        # 版本整数采用库公开返回值 1*10000+18*100+4。
        self.cv = bind(self.cairo, "cairo_version", C.c_int)
        if self.cv() != 11804:
            raise RuntimeError("OSD requires Cairo 1.18.4")
        for name, digest in FONTS.items():
            data = (Path("/usr/share/fonts/truetype/dejavu") / name).read_bytes()
            if hashlib.sha256(data).hexdigest() != digest:
                raise RuntimeError("OSD font digest mismatch: " + name)
        # GError 通过独立指针接收，不能让 C 库将错误对象写进 Python 对象。
        # 三类对象分别由 GLib、GObject 和 Cairo 的公开释放函数回收。
        self.new = bind(self.rsvg, "rsvg_handle_new_from_data", C.c_void_p,
                        C.c_char_p, C.c_size_t, C.POINTER(C.c_void_p))
        # render_document 接受四个 double 的视口，不使用宿主机 DPI 猜尺寸。
        # 整帧渲染只在开发机发生，设备侧只读取两个固定局部画布。
        self.render = bind(self.rsvg, "rsvg_handle_render_document", C.c_int,
                           C.c_void_p, C.c_void_p, C.c_void_p, C.POINTER(C.c_void_p))
        self.surface = bind(self.cairo, "cairo_image_surface_create", C.c_void_p,
                            C.c_int, C.c_int, C.c_int)
        self.context = bind(self.cairo, "cairo_create", C.c_void_p, C.c_void_p)
        self.status = bind(self.cairo, "cairo_status", C.c_int, C.c_void_p)
        self.flush = bind(self.cairo, "cairo_surface_flush", None, C.c_void_p)
        self.stride = bind(self.cairo, "cairo_image_surface_get_stride", C.c_int, C.c_void_p)
        # 像素指针由 Cairo 持有，复制完成之前不能销毁 surface。
        # stride 是真实行跨度，不能假定各平台均为 width*4。
        self.pixels = bind(self.cairo, "cairo_image_surface_get_data", C.c_void_p, C.c_void_p)
        self.png = bind(self.cairo, "cairo_surface_write_to_png", C.c_int, C.c_void_p, C.c_char_p)
        self.destroy = bind(self.cairo, "cairo_destroy", None, C.c_void_p)
        self.finish = bind(self.cairo, "cairo_surface_destroy", None, C.c_void_p)
        self.unref = bind(self.gobj, "g_object_unref", None, C.c_void_p)
        self.error_free = bind(self.glib, "g_error_free", None, C.c_void_p)

    # measure 使用与 SVG 一致的粗体和字号取得字宽，不手写猜测字体度量。
    # Cairo toy text 的单字宽与字模布局对应，源 letter-spacing 再独立加入。
    # 测量对象同样局部释放，不把临时上下文保存在构建缓存或设备端。
    def measure(self, char):
        surface = self.surface(0, 1, 1)
        context = self.context(surface)
        try:
            face = bind(self.cairo, "cairo_select_font_face", None, C.c_void_p, C.c_char_p, C.c_int, C.c_int)
            size = bind(self.cairo, "cairo_set_font_size", None, C.c_void_p, C.c_double)
            extent = bind(self.cairo, "cairo_text_extents", None, C.c_void_p, C.c_char_p, C.c_void_p)
            face(context, b"DejaVu Sans", 0, 1)
            size(context, 23.0)
            values = (C.c_double * 6)()
            extent(context, char.encode(), values)
            if self.status(context):
                raise RuntimeError("OSD glyph metrics failed")
            return math.ceil((values[4] + 0.25) * 4)
        finally:
            self.destroy(context)
            self.finish(surface)

    # Cairo ARGB32 的每像素是本机端序的预乘整数。
    # 先转为数值，再提取各分量，不假定开发机也是小端平台。
    # 可选 PNG 仅供本地主机预览，不属于固件或真实采集媒体。
    def image(self, svg, width, height, preview=None):
        # ET 输出受控的本地 SVG 内容，字模文本只有固定 ASCII 字符。
        # 传入 new_from_data 的字节寿命覆盖该同步调用，不保留悬空指针。
        data = ET.tostring(svg, encoding="utf-8")
        error = C.c_void_p()
        handle = self.new(data, len(data), C.byref(error))
        surface = context = None
        try:
            if not handle:
                raise RuntimeError("invalid local OSD SVG")
            surface = self.surface(0, width, height)
            context = self.context(surface)
            viewport = (C.c_double * 4)(0, 0, width, height)
            if not self.render(handle, context, viewport, C.byref(error)) or self.status(context):
                raise RuntimeError("OSD SVG rendering failed")
            # flush 保证 CPU 读取到渲染后的像素；错误上下文不会发布成素材。
            # 预览写入失败也终止本次生成，以便发现输出目录或格式错误。
            self.flush(surface)
            if preview and self.png(surface, str(preview).encode()):
                raise RuntimeError("OSD preview write failed")
            stride = self.stride(surface)
            # bytes 拷贝取得独立所有权，finally 释放 Cairo 后返回值仍然有效。
            # 仅按固定宽高读取，不消费 SVG 所声明的任意外部尺寸。
            raw = C.string_at(self.pixels(surface), stride * height)
            return [int.from_bytes(raw[y * stride + x * 4:y * stride + x * 4 + 4], sys.byteorder)
                    for y in range(height) for x in range(width)]
        finally:
            # GLib 错误及所有 Cairo 引用均归当前调用，失败也不能遗留。
            if context: self.destroy(context)
            if surface: self.finish(surface)
            if handle: self.unref(handle)
            if error: self.error_free(error)


# premult 返回用于比较的 RGBA 向量，避免透明白色边缘形成黑框。
# alpha 单独参与距离；完全透明的像素强制归入索引零。
def premult(value):
    alpha = value >> 24
    return tuple(((value >> shift) & 255) * alpha // 255 for shift in (16, 8, 0)) + (alpha,)


# pack 对固定图像逐像素量化并成对打包，不把 RGBA 图片安装到设备。
# 调色板只有十六项，运行时没有压缩解码器或动态颜色分配。
def pack(pixels):
    # 预乘空间能同时近似色彩与透明度，半透明黑描边不会被映射成实底。
    # 量化误差只影响抗锯齿细节，两种品牌原色保留独立精确调色板项。
    choices = [premult(v) for v in PALETTE]
    result = []
    for value in pixels:
        # Cairo 输入已经预乘，只拆分，不再重复乘 alpha。
        # 已经预乘的输入不重复乘 alpha，否则白色边缘会错误变暗。
        # 最终 alpha 为零的像素无条件归零，防止透明 RGB 垃圾影响结果。
        point = tuple((value >> shift) & 255 for shift in (16, 8, 0, 24))
        index = min(range(16), key=lambda i: sum((a-b)**2 for a, b in zip(point, choices[i])))
        result.append(index if value >> 24 else 0)
    return [result[i] | result[i+1] << 4 for i in range(0, len(result), 2)]


# emit_array 写纯数值静态数组，输出可由主机和 ARM 编译器共同消费。
# 头文件由 CMake 放在构建目录，禁止回写 media/src。
def emit_array(name, kind, values, per_line, convert):
    lines = ["static const " + kind + " " + name + "[] = {"]
    for start in range(0, len(values), per_line):
        lines.append("    " + ", ".join(convert(v) for v in values[start:start+per_line]) + ",")
    return "\n".join(lines + ["};"])


# main 只处理本仓库受控版式，拒绝未知视口以防裁剪后静默丢水印。
# logo 从原品牌组所在像素直接裁剪，颜色和两个圆角方块均来自 SVG。
# 字模继承时间文本样式，示例日期会替换成单个运行时允许的字符。
# 固定 32x36 字模留出描边边界，进位使用四分之一像素避免累计挤压。
# 每张字模左侧四像素是保护区，运行时透明像素不会覆盖相邻字形。
def main():
    parser = argparse.ArgumentParser(description="Generate fixed OSD CLUT4 assets offline")
    parser.add_argument("--svg", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--preview", type=Path)
    args = parser.parse_args()
    # 字体查找只读取固定字体目录，不受用户 fontconfig 替换或远程字体影响。
    # 生成目录独立承载 fontconfig 配置与缓存，不改开发机全局配置。
    args.output.parent.mkdir(parents=True, exist_ok=True)
    config = args.output.parent / "fonts.conf"
    config.write_text("<fontconfig><dir>/usr/share/fonts/truetype/dejavu</dir>"
                      "<cachedir>" + str(args.output.parent.resolve() / "font-cache") + "</cachedir></fontconfig>")
    os.environ["FONTCONFIG_FILE"] = str(config.resolve())
    source = ET.fromstring(args.svg.read_bytes())
    if source.get("viewBox") != "0 0 1280 720":
        raise RuntimeError("OSD requires the reviewed 1280x720 SVG")
    timestamp = source.find(".//*[@id='Timestamp-Text']")
    if timestamp is None or source.find(".//*[@id='OSD-Cubee-Brand-Bottom-Right']") is None:
        raise RuntimeError("OSD SVG groups missing")
    # 字模度量和裁剪位置是已审查版式的一部分，变更后需要同步代码。
    # 不让修改字号或移动组之后仍生成被裁断但看似成功的水印。
    if timestamp.get("font-size") != "23" or timestamp.get("letter-spacing") != "0.25":
        raise RuntimeError("OSD time style changed; review glyph metrics first")
    if source.find(".//*[@id='OSD-Cubee-Brand-Bottom-Right']").get("transform") != "translate(1110 655)":
        raise RuntimeError("OSD brand moved; review crop bounds first")
    for text in source.iter(NS + "text"):
        text.set("font-family", "DejaVu Sans")
    renderer = Renderer()
    # 品牌图形直接来自完整 SVG 的右下角，不手工重画文字或方块。
    # 裁剪框留出描边边界，宽高为偶数，适合 SDK CLUT4 原生打包。
    full = renderer.image(source, 1280, 720, args.preview)
    logo = [full[y*1280+x] for y in range(654, 702) for x in range(1108, 1244)]
    atlas = []
    # 时间字模来自原时间 text 样式，示例日期的整段文字不会写入数组。
    # 空格同样生成透明 tile，其前进宽度独立保存，不显示占位矩形。
    for char in CHARS:
        tile = ET.Element(NS + "svg", width="32", height="36", viewBox="0 0 32 36")
        text = copy.deepcopy(timestamp)
        text.set("x", "4")
        text.set("y", "28")
        text.text = char
        tile.append(text)
        atlas.extend(pack(renderer.image(tile, 32, 36)))
    # 数字等宽，符号与 AM/PM 各有固定宽度；字距来自源 SVG 的 0.25px。
    # 不使用 SVG 示例字符串长度推断实际 12 小时制文本，C 端有独立上限。
    advances = [renderer.measure(char) for char in CHARS]
    # 所有数组具有内部链接，单个消费翻译单元负责静态字节的生命周期。
    # 生成头文件含 include guard，防止一次编译中被重复展开。
    output = ["// Generated in build directory from the reviewed SVG; do not edit.",
              "#ifndef CUBEE_OSD_ASSETS_H", "#define CUBEE_OSD_ASSETS_H", "#include <stdint.h>",
              '#define CUBEE_OSD_CHARACTERS "' + CHARS + '"',
              emit_array("cubee_osd_palette", "uint32_t", PALETTE, 4, lambda x: f"0x{x:08x}U"),
              emit_array("cubee_osd_advances", "unsigned char", advances, 16, str),
              emit_array("cubee_osd_glyphs", "unsigned char", atlas, 24, lambda x: f"0x{x:02x}"),
              emit_array("cubee_osd_logo", "unsigned char", pack(logo), 24, lambda x: f"0x{x:02x}"),
              "#endif", ""]
    args.output.parent.mkdir(parents=True, exist_ok=True)
    # 只有全部帧成功渲染和打包后才写出最终头文件，不制造空白降级产物。
    # CMake 依赖原 SVG 和脚本，修改输入后重新生成，再交给 ARM 编译器。
    args.output.write_text("\n".join(output))
    print("OSD assets generated from SVG SHA256 " + hashlib.sha256(args.svg.read_bytes()).hexdigest())


# 任何渲染、字体或文件错误终止构建，不生成空白水印冒充成功。
if __name__ == "__main__":
    main()
