"""把仓库固定的 TZif 归档嵌入只读区，目标机无需 Python 或解压库。"""
import pathlib
import re
import struct
import sys
import zipfile


# 数字既可以是整小时，也可包含分钟和秒。
# 缺少的低位不会产生额外偏移。
def seconds(text):
    # POSIX 时间可以跨日或为负，不能按 24 小时取模。
    # 符号同时作用于小时和分钟。
    parts = [int(n) for n in text.lstrip("+-").split(":")]
    result = sum(n * scale for n, scale in zip(parts, (3600, 60, 1)))
    return -result if text.startswith("-") else result


def rule(text):
    # 现有归档使用月、周、星期三元组，未知规则在构建期失败。
    # 未显式标注切换钟点时按当地 02:00 处理。
    # 规则中的斜杠只分隔日期与当日切换时刻。
    # 日期分量在输出前须保持月、周、星期的顺序。
    date, _, clock = text.partition("/")
    if not re.fullmatch(r"M\d+\.\d+\.\d+", date):
        raise ValueError("unsupported transition rule")
    return "{" + date[1:].replace(".", ",") + "," + str(seconds(clock or "2")) + "}"


def tables(data):
    # TZif v2/v3 的第二组数据包含有符号 64 位时间。
    # 已知旧版的 32 位表长度由头中的六项计数决定。
    if len(data) > 65536 or data[:5] not in (b"TZif2", b"TZif3"):
        raise ValueError("invalid zone")
    # 跳过旧区段时按头中的计数顺序逐项计算字节。
    # 每条旧转换包括四字节时间和一个类型编号。
    pos = 44 + sum(n*w for n, w in zip(struct.unpack_from(">6I", data, 20), (1, 1, 8, 5, 6, 1)))
    _, _, _, count, types, _ = struct.unpack_from(">6I", data, pos+20)
    # 输出到 C 端的起点直接指向第二组转换数据。
    # 其余字段的访问都以此位置为基准。
    pos += 44
    # 运行端直接索引每个六字节类型记录。
    # 必须确保类型表存在、完整且转换引用没有越界。
    if not types or pos+9*count+types*6 > len(data) or any(
            i >= types for i in data[pos+8*count:pos+9*count]):
        raise ValueError("invalid transition index")
    # 最后一次明确转换之后按尾部 POSIX 规则计算，保留南半球跨年夏令时。
    # 固定偏移时区仍使用 TZif 中的实际历史记录。
    spec = data.split(b"\n")[-2].decode("ascii").split(",")
    # 没有切换规则时保留历史表，规则结构以零月作为禁用标记。
    if len(spec) == 1:
        return f"{pos},{count},0,0,{{0}},{{0}}"
    # 带数字或符号的时区别名可以放在尖括号内。
    # 只取偏移量参与运行端计算，名称仍以归档路径为准。
    label = r"(?:[A-Za-z]+|<[^>]+>)"
    offset = r"([-+0-9:]+)"
    match = re.fullmatch(label + offset + label + offset + "?", spec[0])
    if not match:
        raise ValueError("invalid POSIX offset")
    # POSIX 表示还需加到当地时刻才能得到 UTC 的量。
    # 生成表采用相反的方向，夏令时差省略时前移一小时。
    base = -seconds(match[1])
    dst = -seconds(match[2]) if match[2] else base+3600
    return f"{pos},{count},{base},{dst},{rule(spec[1])},{rule(spec[2])}"


def generate(src, dest):
    # 别名引用同一份 TZif 字节，只给每个名字保留表项。
    # 产物只放在对应架构的构建目录中。
    blob, offsets, entries = bytearray(), {}, []
    with zipfile.ZipFile(src) as archive:
        # 排序必须与 C 端按名字二分查找一致。
        # 只允许能原样写入 C 字符串的标识符。
        for name in sorted(archive.namelist()):
            if len(name) > 64 or not re.fullmatch(r"[a-zA-Z0-9_+/-]+", name):
                raise ValueError("invalid IANA name")
            data = archive.read(name)
            if data not in offsets:
                offsets[data] = len(blob)
                blob.extend(data)
            entries.append(f'{{"{name}",{offsets[data]},{len(data)},{tables(data)}}},\n')
    # 先验证全部条目，再打开最终输出。
    # 输出只使用可移植的数字和 ASCII 标识，不依赖主机当前时区。
    with pathlib.Path(dest).open("w", encoding="ascii") as out:
        out.write("static const uint8_t tz_data[] = {\n")
        for pos in range(0, len(blob), 32):
            out.write(",".join(map(str, blob[pos:pos+32])) + ",\n")
        out.write("};\nstatic const struct cubee_zone zones[] = {\n")
        out.writelines(entries)
        out.write("};\n")


if __name__ == "__main__":
    generate(*sys.argv[1:])
