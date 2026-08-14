#!/usr/bin/env python3
"""Generate the flat pastel artwork used by the project README."""

from __future__ import annotations

import argparse
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont


ROOT = Path(__file__).resolve().parent.parent
DEFAULT_OUTPUT = ROOT / "docs" / "assets" / "readme"

CANVAS = "#F8F6FF"
INK = "#29263B"
MUTED = "#68627C"
WHITE = "#FFFFFF"
LAVENDER = "#C9BCFF"
LAVENDER_DARK = "#7563B6"
BLUE = "#B9DFFF"
BLUE_DARK = "#477DA6"
MINT = "#BDEBD8"
MINT_DARK = "#3C8065"
PEACH = "#FFD4BA"
PEACH_DARK = "#A86643"
PINK = "#F5C4D8"
YELLOW = "#F5E6A9"
LINE = "#DCD6ED"

FONT_CANDIDATES = {
    "regular": (
        "/usr/share/fonts/aajohan-comfortaa-fonts/Comfortaa-Regular.otf",
        "/usr/share/fonts/truetype/comfortaa/Comfortaa-Regular.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
    ),
    "medium": (
        "/usr/share/fonts/aajohan-comfortaa-fonts/Comfortaa-Medium.otf",
        "/usr/share/fonts/truetype/comfortaa/Comfortaa-Medium.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
    ),
    "bold": (
        "/usr/share/fonts/aajohan-comfortaa-fonts/Comfortaa-Bold.otf",
        "/usr/share/fonts/truetype/comfortaa/Comfortaa-Bold.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
    ),
}


def font(style: str, size: int) -> ImageFont.FreeTypeFont:
    for candidate in FONT_CANDIDATES[style]:
        path = Path(candidate)
        if path.is_file():
            return ImageFont.truetype(path, size)
    raise FileNotFoundError(f"no usable {style} font found")


def text_size(draw: ImageDraw.ImageDraw, label: str, face: ImageFont.FreeTypeFont) -> tuple[int, int]:
    box = draw.textbbox((0, 0), label, font=face)
    return box[2] - box[0], box[3] - box[1]


def centered_text(
    draw: ImageDraw.ImageDraw,
    box: tuple[int, int, int, int],
    label: str,
    face: ImageFont.FreeTypeFont,
    color: str,
) -> None:
    width, height = text_size(draw, label, face)
    left, top, right, bottom = box
    draw.text(
        (left + (right - left - width) / 2, top + (bottom - top - height) / 2),
        label,
        font=face,
        fill=color,
    )


def pill(
    draw: ImageDraw.ImageDraw,
    position: tuple[int, int],
    label: str,
    fill: str,
    color: str,
) -> int:
    face = font("bold", 24)
    width, _ = text_size(draw, label, face)
    left, top = position
    right = left + width + 46
    draw.rounded_rectangle((left, top, right, top + 56), radius=28, fill=fill)
    centered_text(draw, (left, top, right, top + 56), label, face, color)
    return right


def down_arrow(draw: ImageDraw.ImageDraw, x: int, top: int, bottom: int) -> None:
    draw.line((x, top, x, bottom - 14), fill=INK, width=5)
    draw.polygon(
        ((x - 11, bottom - 20), (x + 11, bottom - 20), (x, bottom)),
        fill=INK,
    )


def draw_hero(output: Path) -> None:
    image = Image.new("RGB", (1920, 680), CANVAS)
    draw = ImageDraw.Draw(image)

    draw.rounded_rectangle((-90, 500, 420, 790), radius=110, fill=BLUE)
    draw.ellipse((1640, -150, 2020, 230), fill=PEACH)
    draw.rounded_rectangle((1450, 565, 1830, 635), radius=35, fill=PINK)
    draw.ellipse((1770, 500, 1810, 540), fill=LAVENDER_DARK)
    draw.ellipse((150, 70, 186, 106), fill=MINT_DARK)

    draw.text((118, 126), "NEVA", font=font("bold", 142), fill=INK)
    draw.text(
        (126, 300),
        "Capability-oriented microkernel",
        font=font("medium", 42),
        fill=MUTED,
    )
    draw.text(
        (126, 370),
        "Small mechanisms. Explicit authority. Isolated services.",
        font=font("regular", 28),
        fill=INK,
    )

    cursor = 126
    for label, background, foreground in (
        ("AARCH64", LAVENDER, LAVENDER_DARK),
        ("C23", MINT, MINT_DARK),
        ("QEMU VIRT", PEACH, PEACH_DARK),
    ):
        cursor = pill(draw, (cursor, 450), label, background, foreground) + 18

    stack_left = 1190
    stack_right = 1690
    cards = (
        (92, 225, "EL0 SERVICES", "policy and applications", PINK, PEACH_DARK),
        (284, 417, "KERNEL MECHANISMS", "isolation and capability checks", LAVENDER, LAVENDER_DARK),
        (476, 609, "ARM64 PLATFORM", "interrupts, timer, UART, VirtIO", MINT, MINT_DARK),
    )
    for top, bottom, title, subtitle, background, accent in cards:
        draw.rounded_rectangle(
            (stack_left, top, stack_right, bottom),
            radius=42,
            fill=background,
            outline=WHITE,
            width=5,
        )
        draw.ellipse((stack_left + 34, top + 42, stack_left + 72, top + 80), fill=accent)
        draw.text((stack_left + 94, top + 34), title, font=font("bold", 27), fill=INK)
        draw.text((stack_left + 94, top + 85), subtitle, font=font("regular", 22), fill=MUTED)

    down_arrow(draw, 1440, 228, 278)
    down_arrow(draw, 1440, 420, 470)

    for x, y, fill in (
        (1070, 170, BLUE),
        (1745, 300, YELLOW),
        (1085, 535, PEACH),
        (1765, 570, BLUE),
    ):
        draw.line((x, y, 1190 if x < 1200 else 1690, y), fill=LINE, width=5)
        draw.ellipse((x - 30, y - 30, x + 30, y + 30), fill=fill, outline=WHITE, width=5)

    image.save(output / "neva-hero.png", optimize=True)


def draw_shield(draw: ImageDraw.ImageDraw, center: tuple[int, int], color: str) -> None:
    x, y = center
    points = ((x, y - 55), (x + 55, y - 32), (x + 45, y + 34), (x, y + 68), (x - 45, y + 34), (x - 55, y - 32))
    draw.polygon(points, fill=color)
    draw.line((x - 24, y + 2, x - 5, y + 22, x + 31, y - 20), fill=WHITE, width=12, joint="curve")


def draw_links(draw: ImageDraw.ImageDraw, center: tuple[int, int], color: str) -> None:
    x, y = center
    draw.rounded_rectangle((x - 72, y - 28, x + 5, y + 28), radius=27, outline=color, width=14)
    draw.rounded_rectangle((x - 5, y - 28, x + 72, y + 28), radius=27, outline=color, width=14)
    draw.line((x - 20, y, x + 20, y), fill=color, width=14)


def draw_services(draw: ImageDraw.ImageDraw, center: tuple[int, int], color: str) -> None:
    x, y = center
    for row in range(2):
        for column in range(3):
            left = x - 76 + column * 55
            top = y - 51 + row * 62
            draw.rounded_rectangle((left, top, left + 42, top + 42), radius=12, fill=color)


def draw_check_ring(draw: ImageDraw.ImageDraw, center: tuple[int, int], color: str) -> None:
    x, y = center
    draw.ellipse((x - 62, y - 62, x + 62, y + 62), outline=color, width=15)
    draw.line((x - 34, y + 2, x - 8, y + 29, x + 42, y - 30), fill=color, width=14, joint="curve")


def draw_pillars(output: Path) -> None:
    image = Image.new("RGB", (1920, 470), WHITE)
    draw = ImageDraw.Draw(image)
    draw.rounded_rectangle((24, 24, 1896, 446), radius=54, fill=CANVAS)

    cards = (
        ("ISOLATION", "Independent address spaces", "with guarded W^X mappings", LAVENDER, LAVENDER_DARK, draw_shield),
        ("CAPABILITIES", "Typed, rights-checked handles", "with transfer and revocation", BLUE, BLUE_DARK, draw_links),
        ("EL0 SERVICES", "Policy outside the kernel", "behind explicit authority", PEACH, PEACH_DARK, draw_services),
        (
            "VERIFICATION",
            "Host, fuzz, fault, and SMP",
            "coverage in one build system",
            MINT,
            MINT_DARK,
            draw_check_ring,
        ),
    )

    card_width = 420
    gap = 36
    left = 66
    for title, line_one, line_two, background, accent, icon in cards:
        right = left + card_width
        draw.rounded_rectangle((left, 62, right, 408), radius=40, fill=WHITE)
        draw.rounded_rectangle((left + 24, 84, right - 24, 224), radius=32, fill=background)
        icon(draw, ((left + right) // 2, 154), accent)
        centered_text(draw, (left + 20, 250, right - 20, 292), title, font("bold", 27), INK)
        centered_text(draw, (left + 20, 310, right - 20, 342), line_one, font("medium", 19), MUTED)
        centered_text(draw, (left + 20, 346, right - 20, 378), line_two, font("regular", 18), MUTED)
        left = right + gap

    image.save(output / "neva-pillars.png", optimize=True)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, default=DEFAULT_OUTPUT)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    draw_hero(args.output)
    draw_pillars(args.output)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
