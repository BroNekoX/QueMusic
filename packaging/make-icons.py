#!/usr/bin/env python3
"""从一方形设计稿生成各平台的应用图标，并校验仓库里的产物没和设计稿脱节。

子命令：

    macos   合成 macOS 画布 PNG。--style modern（默认，macOS 26+ 新规范：
            瓷贴主体铺满整张画布、无留白无圆角，系统自动裁 squircle 并加玻璃
            质感）或 --style legacy（旧网格：824/1024 主体 + 透明留白 + 185.4
            圆角，供 macOS 15 及更早版本的运行时兜底图标与 DMG 卷标图标使用，
            这两处系统都不会自动裁圆角）。
    icns    从设计稿直接产出 resources/app/icon.icns（modern 画布逐档合成，
            sips + iconutil，仅 macOS）。16→512 + @2x，源图只有 512px 时不做
            1024 放大档（Dock/Finder 实际渲染不超过 512px）。
    tray    从设计稿抠出音符剪影（剔除白色瓷贴与浅灰阴影），填纯黑，合成
            菜单栏托盘用的 macOS template 图标（16px + 32px @2x）。产物入库，
            应用运行时直接读取，不做任何运行时抠图。
    ico     生成多尺寸 Windows .ico（16→256，≤128 用 32bpp BMP，256 用 PNG 压缩）。
    linux   生成 freedesktop hicolor 用的 PNG（16→512）。
    check   校验 resources/icon.ico、resources/icons/、resources/app/icon.icns
            是否完整、是否落后于设计稿。
    all     macos（modern + legacy 画布）+ icns + tray + ico + linux。

    python3 packaging/make-icons.py all
    python3 packaging/make-icons.py check

为什么 macOS 要两套样式：
    macOS 26（Tahoe）起应用图标改为「全出血方形 + 系统自动裁 squircle」的新
    规范；带留白/自带圆角的旧式图标会被系统塞进灰色玻璃底板，显得又小又方。
    但 macOS 15 及更早版本不会自动裁圆角，全出血图会显示成直角方形，DMG 卷标
    图标同样不会被裁。因此：
      - .icns 用 modern 全出血（Finder 与 26+ 的 Dock 都正确）；
      - 运行时对 ≤15 系统（或未打包的开发运行）用 legacy 留白圆角画布兜底
        setWindowIcon；26+ 的 bundle 运行不设置 windowIcon，交给系统渲染；
      - DMG 卷标图标用 legacy 画布。
    旧网格参数：1024×1024 画布 + 居中 824×824 圆角主体（四周 100px 透明留白），
    主体圆角半径 185.4px。铺满整张画布的图在旧系统的 Dock 里会比系统图标
    大约 24%（1024/824）。

源图默认取 resources/originicon.png（设计原图），没有就用 resources/icon.png。
只有 Pillow 依赖；源图建议 >= 512×512，脚本只缩小不放大（modern 画布的瓷贴
检测可以把 512px 源图的主体铺满 ≤512px 的任意档位，同样不放大）。
"""

from __future__ import annotations

import argparse
import io
import os
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

from PIL import Image, ImageChops, ImageDraw, ImageStat

ROOT = Path(__file__).resolve().parent.parent
RESOURCES = ROOT / "resources"

# Apple 旧版 macOS 应用图标网格（Big Sur ～ 15）；26+ 新规范由系统裁切，见文首
CANVAS = 1024
BODY = 824
RADIUS = 185.4  # 相对 824 主体；约为主体的 22.5%
EXPONENT = 5.0  # 圆角的「连续曲率」程度，5 接近 Apple 的 squircle

ICO_SIZES = (16, 20, 24, 32, 40, 48, 64, 128, 256)
LINUX_SIZES = (16, 24, 32, 48, 64, 128, 256, 512)

# .icns 实际像素档；@2x 命名映射出全部标准槽位（icon_16x16 … icon_512x512）
ICNS_SIZES = (16, 32, 64, 128, 256, 512)
ICNS_MAX_SIZE = 512  # 源图只有 512px：跳过 icon_512x512@2x（1024）放大档

# 托盘 template 图标：画布 16pt（@2x 32px），音符内容约占 75%
TRAY_CANVAS = 16
TRAY_CONTENT_RATIO = 0.75

DEFAULT_SOURCES = (RESOURCES / "originicon.png", RESOURCES / "icon.png")

# 设计稿改了但忘记重跑 icon 生成时，差异一般远大于这个值（0-255 的通道均值）
STALE_THRESHOLD = 4.0


# --------------------------------------------------------------------------
# 公共
# --------------------------------------------------------------------------
def pick_source(explicit: str | None) -> tuple[Image.Image, Path]:
    candidates = (Path(explicit).resolve(),) if explicit else DEFAULT_SOURCES
    for path in candidates:
        if path.is_file():
            src = Image.open(path).convert("RGBA")
            if src.width != src.height:
                raise SystemExit(f"错误：源图标必须是正方形，当前 {path} 是 {src.width}×{src.height}")
            print(f"源图标：{_rel(path)} ({src.width}×{src.height})")
            return src, path
    if explicit:
        raise SystemExit(f"错误：找不到源图标 {explicit}")
    raise SystemExit("错误：找不到 resources/originicon.png 或 resources/icon.png")


def _rel(path: Path) -> str:
    try:
        return str(path.relative_to(ROOT))
    except ValueError:
        return str(path)


def _flatten(im: Image.Image, bg: tuple[int, int, int] = (128, 128, 128)) -> Image.Image:
    """把带 alpha 的图压到中性底色上，方便做像素比较。"""
    base = Image.new("RGBA", im.size, (*bg, 255))
    base.alpha_composite(im.convert("RGBA"))
    return base.convert("RGB")


def _mean_diff(a: Image.Image, b: Image.Image) -> float:
    diff = ImageChops.difference(_flatten(a), _flatten(b))
    means = ImageStat.Stat(diff).mean
    return float(sum(means) / len(means))


# --------------------------------------------------------------------------
# macOS 画布（modern / legacy 两种样式）
# --------------------------------------------------------------------------
def tile_bbox(src: Image.Image) -> tuple[int, int, int, int]:
    """设计稿里「白色瓷贴」主体的包围盒。

    取「不透明且近白」的像素范围，天然排除四角透明区域与瓷贴外的浅灰投影。
    检测不到足够大的主体时退回整张图（兼容非白底设计稿）。
    """
    r, g, b, a = src.split()
    near_white = ImageChops.darker(ImageChops.darker(r, g), b).point(lambda v: 255 if v >= 245 else 0)
    opaque = a.point(lambda v: 255 if v >= 200 else 0)
    bbox = ImageChops.multiply(near_white, opaque).getbbox()
    limit = (src.width * 0.5, src.height * 0.5)
    if bbox and bbox[2] - bbox[0] >= limit[0] and bbox[3] - bbox[1] >= limit[1]:
        return bbox
    return (0, 0, src.width, src.height)


def build_modern_canvas(src: Image.Image, canvas: int) -> Image.Image:
    """macOS 26+ 新规范画布：瓷贴主体铺满画布，无留白无圆角。

    底色取瓷贴上边缘的均值色，把瓷贴自带的圆角缺口填成不透明——系统裁切时
    角部必须是不透明的，否则又会被识别为「非 squircle」而加灰色底板。
    """
    tile = src.crop(tile_bbox(src))
    w, h = tile.size
    edge = tile.crop((w // 4, 1, w * 3 // 4, 4)).convert("RGB")
    fill = tuple(int(round(v)) for v in ImageStat.Stat(edge).mean)

    out = Image.new("RGBA", (canvas, canvas), (*fill, 255))
    out.alpha_composite(tile.resize((canvas, canvas), Image.LANCZOS))
    return out


def body_mask(size: int, radius: float, exponent: float, supersample: int = 4) -> Image.Image:
    """返回 size×size 的灰度遮罩：中间是半径为 radius 的连续圆角方形。

    纯 Pillow 实现（不依赖 numpy）：在 supersample 倍分辨率上画「十字矩形 + 四个
    圆角多边形」，再 BOX 降采样，得到和逐像素超采样等价的抗锯齿 alpha。
    曲线在角部局部坐标里是 x^exponent + y^exponent = 1。
    """
    scale = max(1, int(supersample))
    n = size * scale
    r = radius * scale

    mask = Image.new("L", (n, n), 0)
    draw = ImageDraw.Draw(mask)

    # 去掉四个角之后的两块矩形
    draw.rectangle([0, r, n, n - r], fill=255)
    draw.rectangle([r, 0, n - r, n], fill=255)

    # 角部曲线：t 从 0→1，从 (r,0) 走到 (0,r)
    steps = 256
    curve = []
    for i in range(steps + 1):
        t = i / steps
        q = (1.0 - t ** exponent) ** (1.0 / exponent)
        curve.append((r * (1.0 - t), r * (1.0 - q)))

    # 每个角的「内侧」：曲线 + 朝向中心的角点 (r, r)，补上十字矩形没盖住的四块
    mirrors = (
        lambda x, y: (x, y),            # 左上
        lambda x, y: (n - x, y),        # 右上
        lambda x, y: (x, n - y),        # 左下
        lambda x, y: (n - x, n - y),    # 右下
    )
    for mirror in mirrors:
        draw.polygon([mirror(x, y) for x, y in curve] + [mirror(r, r)], fill=255)

    return mask.resize((size, size), Image.BOX)


def build_legacy_canvas(src: Image.Image, canvas: int, body: int, radius: float, exponent: float) -> Image.Image:
    """旧网格画布（Big Sur ～ 15）：居中主体 + 透明留白 + 自带圆角。"""
    if src.width < body:
        print(
            f"警告：源图 {src.width}px 小于主体 {body}px，会放大 {body / src.width:.2f}×，"
            "大尺寸下会偏糊；建议换成 >= 1024px 的导出图。",
            file=sys.stderr,
        )
    art = src.resize((body, body), Image.LANCZOS)
    if radius > 0:
        mask = body_mask(body, min(radius, body / 2), exponent)
        art.putalpha(Image.composite(art.getchannel("A"), Image.new("L", art.size, 0), mask))

    out = Image.new("RGBA", (canvas, canvas), (0, 0, 0, 0))
    offset = (canvas - body) // 2
    out.alpha_composite(art, (offset, offset))
    return out


# --------------------------------------------------------------------------
# Windows .ico
# --------------------------------------------------------------------------
def _ico_dib(img: Image.Image) -> bytes:
    """32bpp BMP（含 AND 掩码），Windows XP 以来所有尺寸都能读。"""
    w, h = img.size
    px = img.load()
    header = struct.pack("<IiiHHIIiiII", 40, w, h * 2, 1, 32, 0, w * h * 4, 0, 0, 0, 0)
    xor = bytearray()
    for y in range(h - 1, -1, -1):  # BMP 是自下而上
        for x in range(w):
            r, g, b, a = px[x, y]
            xor += bytes((b, g, r, a))
    stride = ((w + 31) // 32) * 4
    mask = bytearray()
    for y in range(h - 1, -1, -1):
        row = bytearray(stride)
        for x in range(w):
            if px[x, y][3] < 128:
                row[x >> 3] |= 0x80 >> (x & 7)
        mask += row
    return header + bytes(xor) + bytes(mask)


def write_ico(img: Image.Image, out_path: Path, sizes) -> list[tuple[int, str, int]]:
    """写多尺寸 ICO：<=128 用 BMP（兼容性最好），256 用 PNG（体积小）。"""
    payloads: list[tuple[int, bytes, str]] = []
    for size in sorted(set(sizes)):
        if size > img.width:
            print(f"跳过 {size}px：源图只有 {img.width}px", file=sys.stderr)
            continue
        frame = img.resize((size, size), Image.LANCZOS)
        if size >= 256:
            buf = io.BytesIO()
            frame.save(buf, "PNG")
            payloads.append((size, buf.getvalue(), "png"))
        else:
            payloads.append((size, _ico_dib(frame), "bmp"))

    out = bytearray(struct.pack("<HHH", 0, 1, len(payloads)))
    offset = 6 + 16 * len(payloads)
    for size, data, _kind in payloads:
        out += struct.pack(
            "<BBBBHHII",
            0 if size >= 256 else size,  # 0 表示 256
            0 if size >= 256 else size,
            0, 0, 1, 32, len(data), offset,
        )
        offset += len(data)
    for _size, data, _kind in payloads:
        out += data

    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_bytes(bytes(out))
    return [(size, kind, len(data)) for size, data, kind in payloads]


# --------------------------------------------------------------------------
# 生成入口
# --------------------------------------------------------------------------
def generate_macos(src: Image.Image, out: Path, style: str, canvas: int,
                   body: int, radius: float, exponent: float) -> str:
    if style == "modern":
        canvas_img = build_modern_canvas(src, canvas)
        desc = "modern 全出血（macOS 26+ 系统自动裁 squircle）"
    else:
        canvas_img = build_legacy_canvas(src, canvas, body, radius, exponent)
        desc = f"legacy 旧网格，主体 {body}px（留白 {(canvas - body) // 2}px），圆角 {radius:.1f}px"
    out.parent.mkdir(parents=True, exist_ok=True)
    canvas_img.save(out, "PNG")
    return f"{out.name}: {canvas}×{canvas}，{desc}"


def generate_icns(src: Image.Image, out: Path, max_size: int) -> str:
    """从设计稿逐档合成 modern 画布，sips + iconutil 打成 .icns（仅 macOS）。"""
    for tool in ("sips", "iconutil"):
        if not shutil.which(tool):
            raise SystemExit(f"错误：icns 子命令需要 macOS 自带的 {tool}")
    iconset = Path(tempfile.mkdtemp(prefix="quemusic-iconset-")) / "icon.iconset"
    iconset.mkdir(parents=True)
    out.parent.mkdir(parents=True, exist_ok=True)
    entries = [
        ("icon_16x16.png", 16), ("icon_16x16@2x.png", 32),
        ("icon_32x32.png", 32), ("icon_32x32@2x.png", 64),
        ("icon_128x128.png", 128), ("icon_128x128@2x.png", 256),
        ("icon_256x256.png", 256), ("icon_256x256@2x.png", 512),
        ("icon_512x512.png", 512),
    ]
    made = []
    try:
        for name, size in entries:
            if size > max_size:
                continue
            build_modern_canvas(src, size).save(iconset / name, "PNG")
            made.append(size)
        subprocess.run(
            ["iconutil", "-c", "icns", str(iconset), "-o", str(out)],
            check=True,
        )
    finally:
        shutil.rmtree(iconset.parent, ignore_errors=True)
    return f"{_rel(out)}: {len(made)} 档 -> {sorted(set(made))}px（modern 全出血）"


def build_tray_glyph(src: Image.Image) -> Image.Image:
    """从白色瓷贴设计稿抠出主体剪影：黑色 + alpha（附带的浅灰阴影直接归零）。"""
    flat = _flatten(src, bg=(255, 255, 255))
    r, g, b = flat.split()
    darkest = ImageChops.darker(ImageChops.darker(r, g), b)
    # 按设计稿 min 通道直方图取阈：主体（蓝紫音符）≤ ~150，白色瓷贴 250+，
    # 浅灰投影 ~200-240 归零，140-180 之间线性过渡保留抗锯齿边缘
    alpha = darkest.point(
        lambda v: 255 if v <= 140 else (0 if v >= 180 else round((180 - v) * 255 / 40))
    )
    bbox = alpha.getbbox()
    if not bbox:
        raise SystemExit("错误：未能从设计稿抠出主体剪影（脚本假设白底瓷贴设计稿）")
    glyph = Image.new("RGBA", alpha.size, (0, 0, 0, 255))
    glyph.putalpha(alpha)
    return glyph.crop(bbox)


def generate_tray(src: Image.Image, outdir: Path, base_name: str,
                  canvas: int = TRAY_CANVAS, ratio: float = TRAY_CONTENT_RATIO) -> str:
    """macOS 菜单栏托盘 template 图标：16px + 32px @2x，产物入库、运行时直读。"""
    glyph = build_tray_glyph(src)
    outdir.mkdir(parents=True, exist_ok=True)
    made = []
    for scale in (1, 2):
        size = canvas * scale
        art = glyph.copy()
        art.thumbnail((round(size * ratio),) * 2, Image.LANCZOS)
        out = Image.new("RGBA", (size, size), (0, 0, 0, 0))
        out.alpha_composite(art, ((size - art.width) // 2, (size - art.height) // 2))
        name = f"{base_name}.png" if scale == 1 else f"{base_name}@2x.png"
        out.save(outdir / name, "PNG", optimize=True)
        made.append(name)
    return f"{_rel(outdir)}/{{{','.join(made)}}}（{canvas}pt @{1,2}x，纯黑 + alpha）"


def generate_ico(src: Image.Image, out: Path, sizes) -> str:
    info = write_ico(src, out, sizes)
    return f"{_rel(out)}: {len(info)} 档 -> " + ", ".join(f"{s}px/{k}" for s, k, _ in info)


def generate_linux(src: Image.Image, outdir: Path) -> str:
    outdir.mkdir(parents=True, exist_ok=True)
    done = []
    for size in LINUX_SIZES:
        if size > src.width:
            print(f"跳过 {size}px：源图只有 {src.width}px", file=sys.stderr)
            continue
        src.resize((size, size), Image.LANCZOS).save(outdir / f"{size}.png", "PNG", optimize=True)
        done.append(size)
    return f"{_rel(outdir)}/{{{','.join(str(s) for s in done)}}}.png"


# --------------------------------------------------------------------------
# check
# --------------------------------------------------------------------------
def cmd_check(args: argparse.Namespace) -> int:
    src, src_path = pick_source(args.source)
    problems: list[str] = []
    warnings: list[str] = []

    ico_path = RESOURCES / "icon.ico"
    if not ico_path.is_file():
        problems.append("缺少 resources/icon.ico")
    else:
        ico = Image.open(ico_path)
        have = {s[0] for s in ico.info.get("sizes", [])}
        want = {s for s in ICO_SIZES if s <= src.width}
        if missing := sorted(want - have):
            problems.append(f"resources/icon.ico 缺少 {missing} 这几档")
        for size in sorted(want & have):
            ico.size = (size, size)
            ico.load()
            diff = _mean_diff(ico.convert("RGBA"), src.resize((size, size), Image.LANCZOS))
            if diff > STALE_THRESHOLD:
                warnings.append(f"icon.ico {size}px 与设计稿差异 {diff:.1f}")

    for size in (s for s in LINUX_SIZES if s <= src.width):
        png = RESOURCES / "icons" / f"{size}.png"
        if not png.is_file():
            problems.append(f"缺少 resources/icons/{size}.png")
            continue
        im = Image.open(png).convert("RGBA")
        if im.size != (size, size):
            problems.append(f"resources/icons/{size}.png 尺寸是 {im.size[0]}×{im.size[1]}")
            continue
        diff = _mean_diff(im, src.resize((size, size), Image.LANCZOS))
        if diff > STALE_THRESHOLD:
            warnings.append(f"resources/icons/{size}.png 与设计稿差异 {diff:.1f}")

    icns_path = RESOURCES / "app" / "icon.icns"
    if not icns_path.is_file():
        problems.append("缺少 resources/app/icon.icns（在 macOS 上运行 make-icons.py icns 生成）")
    else:
        try:
            icns = Image.open(icns_path)
            # info["sizes"]：旧版 Pillow 是 (w,h) 列表，新版是 (w,h,scale)；
            # iconutil 会把内容相同的槽位去重（如 icon_16x16@2x == icon_32x32），
            # 因此只要求主要像素档齐全，16px 档允许缺席。
            have: set[int] = set()
            for entry in icns.info.get("sizes", ()):
                w, _h, *rest = entry
                have.add(int(w))
                if rest and rest[0] == 2:
                    have.add(int(w) * 2)
            want = {s for s in ICNS_SIZES if s > 16}
            if missing := sorted(want - have):
                problems.append(f"resources/app/icon.icns 缺少 {missing}px 这几档")
            # Pillow 不支持按尺寸选帧，用最大档与 modern 画布比对新鲜度
            largest = icns.size[0]
            diff = _mean_diff(icns.convert("RGBA"), build_modern_canvas(src, largest))
            if diff > STALE_THRESHOLD:
                warnings.append(f"icon.icns {largest}px 与设计稿差异 {diff:.1f}")
        except (OSError, ValueError) as exc:
            msg = f"resources/app/icon.icns 无法读取：{exc}"
            if sys.platform == "darwin":
                problems.append(msg)
            else:
                # Linux CI 没有 iconutil 生成的确凿语境，个别 Pillow 解码能力
                # 缺失（如 JP2 槽位）时降级为告警；icns 有效性由 macOS workflow 兜底
                warnings.append(msg + "（非 macOS 平台跳过 icns 校验）")

    # 托盘 template 图标：尺寸正确，且必须是纯黑 + alpha（彩图会破坏
    # macOS 菜单栏的 template 深浅色自适应语义）
    for name, size in (("tray-icon.png", TRAY_CANVAS), ("tray-icon@2x.png", TRAY_CANVAS * 2)):
        png = RESOURCES / name
        if not png.is_file():
            problems.append(f"缺少 resources/{name}（make-icons.py tray 生成）")
            continue
        im = Image.open(png).convert("RGBA")
        if im.size != (size, size):
            problems.append(f"resources/{name} 尺寸是 {im.size[0]}×{im.size[1]}")
            continue
        r, g, b = im.split()[:3]
        if any(ch.getextrema() != (0, 0) for ch in (r, g, b)):
            problems.append(f"resources/{name} 不是纯黑 + alpha，托盘 template 会显示成彩色")

    for line in warnings:
        msg = f"{line}（设计稿改过了？请重跑 make-icons.py）"
        if os.environ.get("GITHUB_ACTIONS") == "true":
            print(f"::warning::{msg}")
        else:
            print(f"警告：{msg}", file=sys.stderr)
    for line in problems:
        print(f"错误：{line}", file=sys.stderr)
    if problems:
        return 1
    print(f"图标资源检查通过（源图 {_rel(src_path)}，ico {len(ICO_SIZES)} 档，hicolor {len(LINUX_SIZES)} 档，icns {len(ICNS_SIZES)} 档）")
    return 0


# --------------------------------------------------------------------------
# CLI
# --------------------------------------------------------------------------
def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="生成 / 校验 macOS、Windows、Linux 应用图标")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p = sub.add_parser("macos", help="合成 macOS 画布 PNG（modern=26+ 全出血 / legacy=旧网格留白圆角）")
    p.add_argument("--style", choices=("modern", "legacy"), default="modern")
    p.add_argument("--source", help="方形源图标（默认 resources/originicon.png → icon.png）")
    p.add_argument("--out", help="默认 resources/app/icon-macos-canvas-<style>.png")
    p.add_argument("--canvas", type=int, default=512, help="画布边长（默认 512）")
    p.add_argument("--body", type=int, default=None, help="legacy 主体边长（默认 canvas*824/1024）")
    p.add_argument("--radius", type=float, default=None, help="legacy 主体圆角半径（默认随 body 等比）")
    p.add_argument("--exponent", type=float, default=EXPONENT)

    p = sub.add_parser("icns", help="生成 resources/app/icon.icns（需 macOS 的 sips + iconutil）")
    p.add_argument("--source")
    p.add_argument("--out", default=str(RESOURCES / "app" / "icon.icns"))
    p.add_argument("--max-size", type=int, default=ICNS_MAX_SIZE,
                   help=f"最大实际像素档（默认 {ICNS_MAX_SIZE}，不做放大档）")

    p = sub.add_parser("tray", help="生成 macOS 托盘 template 单色图标（16 + 32@2x）")
    p.add_argument("--source")
    p.add_argument("--outdir", default=str(RESOURCES))
    p.add_argument("--base-name", default="tray-icon")
    p.add_argument("--canvas", type=int, default=TRAY_CANVAS)
    p.add_argument("--ratio", type=float, default=TRAY_CONTENT_RATIO)

    p = sub.add_parser("ico", help="生成多尺寸 Windows .ico")
    p.add_argument("--source")
    p.add_argument("--out", default=str(RESOURCES / "icon.ico"))
    p.add_argument("--sizes", default=",".join(str(s) for s in ICO_SIZES))

    p = sub.add_parser("linux", help="生成 freedesktop hicolor PNG")
    p.add_argument("--source")
    p.add_argument("--outdir", default=str(RESOURCES / "icons"))

    p = sub.add_parser("check", help="校验产物是否完整、是否落后于设计稿")
    p.add_argument("--source")

    p = sub.add_parser("all", help="macos（modern + legacy 画布）+ icns + tray + ico + linux")
    p.add_argument("--source")

    args = ap.parse_args(argv)

    if args.cmd == "check":
        return cmd_check(args)

    if args.cmd == "macos":
        src, _ = pick_source(args.source)
        body = args.body if args.body is not None else round(args.canvas * BODY / CANVAS)
        radius = args.radius if args.radius is not None else RADIUS * body / BODY
        out = Path(args.out) if args.out else RESOURCES / "app" / f"icon-macos-canvas-{args.style}.png"
        print("已生成 " + generate_macos(src, out, args.style, args.canvas, body, radius, args.exponent))
        return 0

    if args.cmd == "all":
        src, _ = pick_source(args.source)
        for style in ("modern", "legacy"):
            canvas = 512
            body = round(canvas * BODY / CANVAS)
            print("已生成 " + generate_macos(
                src, RESOURCES / "app" / f"icon-macos-canvas-{style}.png",
                style, canvas, body, RADIUS * body / BODY, EXPONENT))
        try:
            print("已生成 " + generate_icns(src, RESOURCES / "app" / "icon.icns", ICNS_MAX_SIZE))
        except SystemExit as exc:  # 非 macOS 平台没有 sips/iconutil，跳过
            print(f"跳过 icns：{exc}", file=sys.stderr)
        print("已生成 " + generate_tray(src, RESOURCES, "tray-icon"))
        print("已生成 " + generate_ico(src, RESOURCES / "icon.ico", ICO_SIZES))
        print("已生成 " + generate_linux(src, RESOURCES / "icons"))
        return 0

    src, _ = pick_source(args.source)
    if args.cmd == "icns":
        print("已生成 " + generate_icns(src, Path(args.out), args.max_size))
    elif args.cmd == "tray":
        print("已生成 " + generate_tray(src, Path(args.outdir), args.base_name, args.canvas, args.ratio))
    elif args.cmd == "ico":
        sizes = [int(s) for s in args.sizes.split(",") if s.strip()]
        print("已生成 " + generate_ico(src, Path(args.out), sizes))
    elif args.cmd == "linux":
        print("已生成 " + generate_linux(src, Path(args.outdir)))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
