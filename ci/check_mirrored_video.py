"""Checks the recordings example/integration_test/mirror_pattern_test.dart
makes (with MIRROR_TEST_VIDEO_DIR) are mirrored as the test asked.

The camera sees a picture whose left half is red and right half blue, so a
mirrored frame has blue on the left. Every frame of each file is read:

* default-mirrored.mp4: every frame mirrored;
* setting-unmirrored.mp4: every frame unmirrored;
* toggle-off.mp4 (setMirror(false) half way): mirrored frames, then
  unmirrored ones, switching once, with at least a fifth of the frames on
  each side;
* toggle-on.mp4 (the next recording on the same camera, setMirror(true)
  half way): unmirrored frames, then mirrored ones, the same way.

Usage: python check_mirrored_video.py <dir> <width> <height>
Needs opencv-python-headless.
"""

import sys

import cv2


def look(frame):
    h, w = frame.shape[:2]

    def colour(x, y):
        b, _, r = (int(v) for v in frame[y, x])
        if r > 150 and b < 100:
            return "red"
        if b > 150 and r < 100:
            return "blue"
        return "other"

    left, right = set(), set()
    for y in (h // 4, h // 2, h * 3 // 4):
        for x in (w // 8, w // 4, w * 3 // 8):
            left.add(colour(x, y))
            right.add(colour(w - 1 - x, y))
    if left == {"blue"} and right == {"red"}:
        return "M"
    if left == {"red"} and right == {"blue"}:
        return "U"
    return "?"


def looks(path, width, height):
    video = cv2.VideoCapture(path)
    if not video.isOpened():
        raise SystemExit(f"::error::cannot open {path}")
    out = []
    while True:
        ok, frame = video.read()
        if not ok:
            break
        if frame.shape[1] != width or frame.shape[0] != height:
            raise SystemExit(
                f"::error::{path}: frame {len(out)} is "
                f"{frame.shape[1]}x{frame.shape[0]}, not {width}x{height}"
            )
        out.append(look(frame))
    return "".join(out)


def switches_once(first, then):
    def check(s):
        return (
            set(s) == {first, then}
            and s == first * s.count(first) + then * s.count(then)
            and min(s.count(first), s.count(then)) >= len(s) // 5
        )

    return check


def main():
    directory, width, height = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
    failed = False
    for name, check in (
        ("default-mirrored", lambda s: set(s) == {"M"}),
        ("setting-unmirrored", lambda s: set(s) == {"U"}),
        ("toggle-off", switches_once("M", "U")),
        ("toggle-on", switches_once("U", "M")),
    ):
        s = looks(f"{directory}/{name}.mp4", width, height)
        ok = len(s) >= 30 and check(s)
        print(f"{name}: {len(s)} frames, {'ok' if ok else 'WRONG'}: {s}")
        if not ok:
            print(f"::error::{name}.mp4 is not mirrored as expected")
            failed = True
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
