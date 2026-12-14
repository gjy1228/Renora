#!/usr/bin/env python3
# 生成 Renora 控制台子集字体 (PSF2, 16x16, 带 Unicode 表)
# Linux VT 控制台字形上限 512: ASCII + 系统可见文本里的汉字 + 常用字补位。
# 任意中文仍需帧缓冲终端 (v0.2), 本字体只保证系统自己的中文不方框。
import os
import struct
import sys
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

BASE = Path(__file__).resolve().parent.parent
OUT = Path(os.environ.get("RENORA_FONT_OUT", BASE / "src" / "renora-cjk.psf"))
W = H = 16
MAX_GLYPHS = int(os.environ.get("RENORA_FONT_MAX", "512"))

SOURCES = os.environ.get("RENORA_FONT_SOURCES", "src/init.c,src/install.sh,make-rootfs.sh").split(",")
EXTRA = (
    "年月日时分秒大小多少上下左右前后里外天人子女父母兄弟姐妹朋友老师学生学校"
    "家国山水火木金土风雨雪云星月阳阴春夏秋冬东南西北中高低长短新旧好坏快慢"
    "来去看听说读写走跑坐站吃喝睡醒工作学习生活快乐幸福健康平安成功失败问题"
    "答案事情地方东西城市乡村道路桥梁河流湖海森林草原天空大地海洋世界"
    "电脑手机网络软件硬件数据文件目录图片音乐视频游戏开发测试发布版本更新下载"
    "上传保存打开关闭删除复制移动重命名搜索查找替换设置选项帮助关于退出登录"
    "注册用户密码账号邮箱电话地址姓名性别年龄生日照片相机镜头画面声音文字"
    "，。、：；？！·—…「」『』《》〈〉（）％＠＃＄＆＊＋－＝／＼｜～"
)

def collect():
    chars = set()
    for rel in SOURCES:
        text = (BASE / rel).read_text(encoding="utf-8", errors="ignore")
        for ch in text:
            if ord(ch) >= 0x2E80:
                chars.add(ch)
    return chars

def main():
    cjk = collect()
    ascii_chars = [chr(c) for c in range(0x20, 0x7F)]
    # 字形索引与 ASCII 码点对齐 (空格=32): 内核擦除字符/旧屏面按旧索引
    # 重解时不乱码, 空白区不会变问号。1..31 槽位填常用字。
    filler = []
    rest = sorted(cjk)
    for ch in EXTRA:
        if len(filler) >= 31:
            break
        if ch not in rest and ch not in filler:
            filler.append(ch)
    ordered = filler + ascii_chars + rest
    for ch in EXTRA:
        if len(ordered) + 1 >= MAX_GLYPHS:
            break
        if ch not in ordered:
            ordered.append(ch)
    glyphs = ["\0"] + ordered
    assert glyphs[32] == " " and glyphs[65] == "A"
    assert len(glyphs) <= MAX_GLYPHS, len(glyphs)

    font_path = "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc"
    font = ImageFont.truetype(font_path, 15, index=2)
    mono_path = "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf"
    mono = ImageFont.truetype(mono_path, 14)

    bitmaps = []
    for ch in glyphs:
        img = Image.new("L", (W, H), 0)
        d = ImageDraw.Draw(img)
        if ch == "\0":
            d.rectangle([2, 2, W - 3, H - 3], outline=255)
        elif ch == " ":
            pass
        else:
            f = mono if ord(ch) < 0x7F else font
            bbox = d.textbbox((0, 0), ch, font=f)
            tw, th = bbox[2] - bbox[0], bbox[3] - bbox[1]
            x = (W - tw) // 2 - bbox[0]
            y = (H - th) // 2 - bbox[1]
            d.text((x, y), ch, font=f, fill=255)
        rows = []
        px = img.load()
        for yy in range(H):
            b0 = b1 = 0
            for xx in range(W):
                if px[xx, yy] >= 96:
                    if xx < 8:
                        b0 |= 0x80 >> xx
                    else:
                        b1 |= 0x80 >> (xx - 8)
            rows += [b0, b1]
        bitmaps.append(bytes(rows))

    charsize = H * ((W + 7) // 8)
    header = struct.pack(
        "<4sIIIIIII",
        bytes([0x72, 0xB5, 0x4A, 0x86]),
        0,
        32,
        1,
        len(glyphs),
        charsize,
        H,
        W,
    )
    table = b""
    for ch in glyphs:
        if ch != "\0":
            table += ch.encode("utf-8")
        table += b"\xff"
    OUT.write_bytes(header + b"".join(bitmaps) + table)
    print(f"font: {OUT} {OUT.stat().st_size} bytes, glyphs={len(glyphs)} "
          f"(ascii={len(ascii_chars)} cjk_from_sources={len(cjk)} "
          f"extra={len(glyphs) - 1 - len(ascii_chars) - len(cjk)})")
    missing = [c for c in sorted(cjk) if c not in glyphs]
    print("missing:", "".join(missing) if missing else "none")

if __name__ == "__main__":
    sys.exit(main())
