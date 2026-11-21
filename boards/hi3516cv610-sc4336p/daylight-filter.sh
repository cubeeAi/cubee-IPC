#!/bin/sh
# iTOP Hi3516CV610 / SC4336P 的日间滤光片在采集端生效，录像和直播共用。
# 本板实测的末值是 0x02。迅为快速测试手册 v1.1 第 21 页给出的末值是 0x03。
set -eu

# GPIO_DIR 是整组寄存器。读出方向后只置低两位，保留 GPIO7 其余引脚的方向。
# bspmd.l 的 0000: 行首字是目标寄存器；读取或格式校验失败时尚未改变任何引脚。
# 厂家工具是按字转储，首字的八位十六进制格式在转为 shell 整数前校验。
dump=$(bspmd.l 0x11097400 4)
direction=$(printf '%s\n' "$dump" | sed -n 's/^0000:[[:space:]]*\([^[:space:]]*\).*/\1/p')
case "$direction" in
    000000[[:xdigit:]][[:xdigit:]]) ;;
    *) echo 'Cubee: cannot read GPIO7 direction' >&2; exit 1 ;;
esac

# 先切换两路引脚复用，再启用输出。原方向为 0 时写入值与实板验证的 0x03 相同。
bspmm 0x17940090 0x00001170
bspmm 0x17940094 0x00001130
bspmm 0x11097400 "$(printf '0x%02x' "$((0x$direction | 3))")"
# 数据地址仅选中 GPIO7 的低两位：GPIO7_1 输出高，GPIO7_0 输出低。
bspmm 0x1109700c 0x02
