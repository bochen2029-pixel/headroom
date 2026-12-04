"""Build the Headroom guide: docs/guide/build/headroom-guide.pdf, in one command.

usage:
    python docs/guide/build.py              typeset the guide from src/*.md
    python docs/guide/build.py --refresh    first redraw img/ui-preview.png (`headroom ui --preview`)
                                            and rewrite src/defaults.toml (`headroom config --defaults`)
                                            with the headroom.exe at the repository's root

The method is Markdown, then pandoc, then XeLaTeX with the template, header and cover in style/
(style/typeset.sh is the one pandoc command). On Windows the typesetting runs inside WSL
(Ubuntu-24.04, invoked with --exec); on Linux it runs natively. It needs pandoc 3.x, XeLaTeX
(TeX Live 2023 or later, with tcolorbox, tocloft, titlesec, fvextra and TikZ), the Liberation fonts,
poppler-utils and Python 3 with Pillow. --refresh runs headroom.exe, so it is Windows only; both
of its commands only draw a picture or print text.

Every build also crops img/ui-preview.png into the pictures the text can show (img/tray-icons.png,
img/flyouts.png, img/panel.png, img/panel-hold.png) and then checks the PDF: pages, embedded fonts, missing glyphs,
overfull lines, unresolved references, leftover placeholders and the pictures. It exits non-zero
when a check fails.
"""
import os
import pathlib
import re
import subprocess
import sys

HERE = pathlib.Path(__file__).resolve().parent
REPO = HERE.parent.parent
WSL = ["wsl", "-d", "Ubuntu-24.04", "-u", "root", "--exec"]
PARTS = ["src/00-front.md", "src/10-user.md", "src/20-admin.md", "src/30-developer.md", "src/40-appendices.md"]
OUT = "build/headroom-guide.pdf"
TIMEOUT_S = 900

# The regions of `headroom ui --preview`'s 840 x 820 sheet (src/ui.cpp, preview_sheet), with a
# margin of the sheet's own background: the tray icon's three bands, the four flyouts, the panel and
# its question, and the question held (the fill at 60%, and full: LET GO TO BLOW).
SHEET = (840, 820)
CROPS = {
    "tray-icons.png": (0, 0, 840, 268),
    "flyouts.png": (10, 264, 820, 430),
    "panel.png": (10, 440, 820, 628),
    "panel-hold.png": (10, 630, 820, 818),
}
SCALE = 3  # pixel art: enlarged by whole pixels, so print shows sharp edges instead of a blur


def to_wsl(path):
    s = pathlib.Path(path).resolve().as_posix()
    if len(s) > 2 and s[1] == ":":
        s = "/mnt/" + s[0].lower() + s[2:]
    return s


def refresh():
    exe = REPO / "headroom.exe"
    if not exe.exists():
        sys.exit(f"build.py: {exe} is not there; build it first (build.bat)")
    preview = HERE / "img" / "ui-preview.png"
    run = subprocess.run([str(exe), "ui", "--preview", str(preview)], capture_output=True, text=True, timeout=60)
    print(run.stdout.strip() or run.stderr.strip(), flush=True)
    if run.returncode != 0:
        sys.exit("build.py: headroom ui --preview failed")
    run = subprocess.run([str(exe), "config", "--defaults"], capture_output=True, timeout=60)
    if run.returncode != 0 or not run.stdout:
        sys.exit("build.py: headroom config --defaults failed")
    (HERE / "src" / "defaults.toml").write_bytes(run.stdout.replace(b"\r\n", b"\n"))
    print(f"wrote src/defaults.toml ({len(run.stdout)} bytes, as `headroom config --defaults` printed it)", flush=True)


def crop():
    from PIL import Image

    sheet = Image.open(HERE / "img" / "ui-preview.png").convert("RGB")
    if sheet.size != SHEET:
        sys.exit(f"build.py: img/ui-preview.png is {sheet.size}, not {SHEET[0]} x {SHEET[1]}: update SHEET and CROPS")
    for name, box in CROPS.items():
        part = sheet.crop(box)
        part = part.resize((part.width * SCALE, part.height * SCALE), Image.NEAREST)
        part.save(HERE / "img" / name, optimize=True)


def check(log_path, pdf_path):
    """The checks every build must pass. Returns the number of failures."""
    failures = 0
    log = log_path.read_text(encoding="utf-8", errors="replace")
    # pandoc runs XeLaTeX more than once; only the last run's messages describe the PDF.
    runs = re.split(r"\[makePDF\] Run #\d+", log)
    last = runs[-1] if len(runs) > 1 else log
    missing = sorted(set(re.findall(r"Missing character: There is no (.+?) in font", last)))
    overfull = re.findall(r"Overfull \\hbox \(([\d.]+)pt too wide\)[^\n]*lines? (\d+)", last)
    undefined = sorted(set(re.findall(r"Reference `([^']+)' on page \d+ undefined", last)))
    wide = [(float(w), line) for w, line in overfull if float(w) > 1.0]
    print(f"missing glyphs: {len(missing)}  overfull lines: {len(overfull)} ({len(wide)} over 1 pt)  "
          f"undefined references: {len(undefined)}")
    for glyph in missing:
        print(f"  MISSING GLYPH {glyph}")
    for width, line in wide:
        print(f"  OVERFULL {width:.1f} pt at input line {line} (see {log_path.name})")
    for ref in undefined:
        print(f"  UNDEFINED REFERENCE {ref}")
    failures += len(missing) + len(wide) + len(undefined)

    text = subprocess.run(["pdftotext", "-layout", str(pdf_path), "-"], capture_output=True, text=True).stdout
    leftovers = sorted(set(re.findall(r"\b(TODO|TBD|FIXME|XXX)\b|\?\?|\[WIP\]|<placeholder>", text)))
    leftovers = [x for x in leftovers if x]
    print(f"placeholders: {len(leftovers)}")
    for x in leftovers:
        print(f"  PLACEHOLDER {x!r}")
    failures += len(leftovers)

    fonts = subprocess.run(["pdffonts", str(pdf_path)], capture_output=True, text=True).stdout.splitlines()[2:]
    not_embedded = [f.split()[0] for f in fonts if f.split()[-5:-4] != ["yes"] and len(f.split()) >= 7]
    names = sorted({re.sub(r"^[A-Z]{6}\+", "", f.split()[0]) for f in fonts if f.strip()})
    print(f"fonts: {len(names)}, not embedded: {len(not_embedded)}  ({', '.join(names)})")
    failures += len(not_embedded)

    images = subprocess.run(["pdfimages", "-list", str(pdf_path)], capture_output=True, text=True).stdout.splitlines()[2:]
    pages = re.search(r"Pages:\s+(\d+)", subprocess.run(["pdfinfo", str(pdf_path)], capture_output=True, text=True).stdout)
    print(f"pages: {pages.group(1) if pages else '?'}  images: {len(images)}")
    wanted = sum(open(HERE / p, encoding="utf-8").read().count("](../img/") for p in PARTS)
    if len(images) < wanted:
        print(f"  IMAGES: {len(images)} in the PDF, {wanted} in the text")
        failures += 1
    return failures


def inside():
    """The build proper: on Linux, or inside WSL."""
    os.chdir(HERE)
    (HERE / "build").mkdir(exist_ok=True)
    crop()
    if not (HERE / "src" / "defaults.toml").exists():
        sys.exit("build.py: src/defaults.toml is missing: run with --refresh on Windows")
    env = dict(os.environ, STYLE=str(HERE / "style"), TOC_DEPTH="2")
    cmd = ["sh", "style/typeset.sh", OUT, "style/cover.tex"] + PARTS
    run = subprocess.run(cmd, env=env, timeout=TIMEOUT_S)
    if run.returncode != 0:
        return run.returncode
    return 1 if check(HERE / "build" / "headroom-guide.log", HERE / OUT) else 0


def main(argv):
    if "--inside" in argv:
        return inside()
    if "--refresh" in argv:
        if os.name != "nt":
            sys.exit("build.py: --refresh runs headroom.exe, so it needs Windows")
        refresh()
    if os.name == "nt":
        script = to_wsl(pathlib.Path(__file__))
        return subprocess.run(WSL + ["python3", script, "--inside"], timeout=TIMEOUT_S).returncode
    return inside()


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
