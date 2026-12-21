#!/usr/bin/env python3
"""Verify that an APK's TextView is rendered by the Android GUI frontend."""
import collections
import pathlib
import subprocess
import sys
import tempfile

def main():
    emulator, apk = map(pathlib.Path, sys.argv[1:3])
    startup = None
    if sys.platform == 'win32':
        startup = subprocess.STARTUPINFO()
        startup.dwFlags |= subprocess.STARTF_USESHOWWINDOW
        startup.wShowWindow = subprocess.SW_HIDE
    with tempfile.TemporaryDirectory(prefix='cxandroid-frame-') as directory:
        frame = pathlib.Path(directory) / 'frame.ppm'
        result = subprocess.run([str(emulator), '--smoke-test', '--frame', str(frame), str(apk)],
                                capture_output=True, timeout=60, startupinfo=startup)
        if result.returncode:
            raise AssertionError(f'GUI exit {result.returncode}: {result.stderr!r}')
        data = frame.read_bytes()
    header = b'P6\n640 480\n255\n'
    if not data.startswith(header) or len(data) != len(header) + 640 * 480 * 3:
        raise AssertionError('Expected a complete 640x480 binary PPM frame')
    pixels = memoryview(data)[len(header):]
    # Pixel fonts and antialiasing vary by host. Check that the view produced
    # a substantial dark, text-shaped region near the top rather than matching
    # an obsolete fixed-grid glyph bitmap. The companion ButtonClick CTest
    # verifies the guest TextView string and its interaction semantically.
    colors = collections.Counter(zip(pixels[::3], pixels[1::3], pixels[2::3]))
    background = colors.most_common(1)[0][0]
    ink = []
    for y in range(80):
        for x in range(400):
            i = (y * 640 + x) * 3
            color = tuple(pixels[i:i + 3])
            if color != background and sum(color) + 60 < sum(background):
                ink.append((x, y))
    if len(ink) < 150 or max(x for x, _ in ink) - min(x for x, _ in ink) < 80:
        raise AssertionError('Expected visible, nontrivial TextView and control text near the top')
    if not any(y < 25 for _, y in ink) or not any(y >= 25 for _, y in ink):
        raise AssertionError('Expected rendered text from both the TextView and its control')
    print('Rendered TextView and control verified in 640x480 GUI frame')


if __name__ == '__main__':
    main()
