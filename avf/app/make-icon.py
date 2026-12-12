#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Writes DarwinDroid's launcher icon (an adaptive icon, 108x108 viewport) into avf/app/res, and an SVG preview of it.

    python3 avf/app/make-icon.py avf/app/res PREVIEW.svg
"""
import sys, os
res, preview = sys.argv[1], sys.argv[2]

def rr(x, y, w, h, r):
    return (f'M{x+r},{y} H{x+w-r} A{r},{r} 0 0 1 {x+w},{y+r} V{y+h-r} A{r},{r} 0 0 1 {x+w-r},{y+h} '
            f'H{x+r} A{r},{r} 0 0 1 {x},{y+h-r} V{y+r} A{r},{r} 0 0 1 {x+r},{y} Z')

# (path, fill, alpha, stroke, stroke width): a tablet in landscape with a desktop of two windows on its screen.
SHAPES = [
    (rr(24, 33, 60, 42, 6), '#0B1220', 0.55, '#FFFFFF', 3.0),            # the tablet
    (rr(49, 47, 27, 20, 2.5), '#BFD7FF', 1.0, None, 0),                  # back window
    (rr(49, 47, 27, 4.5, 2.2), '#5B8DEF', 1.0, None, 0),                 # its title bar
    (rr(32, 40, 30, 22, 2.5), '#FFFFFF', 1.0, None, 0),                  # front window
    (rr(32, 40, 30, 5, 2.2), '#8AB4F8', 1.0, None, 0),                   # its title bar
    (rr(40, 68.5, 28, 2.6, 1.3), '#FFFFFF', 0.85, None, 0),              # a dock
]
BG_TOP, BG_BOTTOM = '#2B4C9B', '#0E7C86'

def vector_paths():
    out = []
    for d, fill, alpha, stroke, width in SHAPES:
        a = f'        <path android:pathData="{d}" android:fillColor="{fill}" android:fillAlpha="{alpha}"'
        if stroke:
            a += f'\n            android:strokeColor="{stroke}" android:strokeWidth="{width}"'
        out.append(a + ' />')
    return '\n'.join(out)

HDR = '<?xml version="1.0" encoding="utf-8"?>\n<!-- SPDX-FileCopyrightText: 2026 DarwinDroid contributors -->\n<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->\n'
fg = HDR + f'''<!-- The launcher icon's foreground (ic_launcher.xml): a tablet showing a desktop with two windows. Original artwork; written by
     avf/app/make-icon.py, with the shapes inside the adaptive icon's 66 dp safe zone. -->
<vector xmlns:android="http://schemas.android.com/apk/res/android"
    android:width="108dp" android:height="108dp" android:viewportWidth="108" android:viewportHeight="108">
{vector_paths()}
</vector>
'''
bg = HDR + f'''<!-- The launcher icon's background: a diagonal blue-to-teal gradient. -->
<vector xmlns:android="http://schemas.android.com/apk/res/android" xmlns:aapt="http://schemas.android.com/aapt"
    android:width="108dp" android:height="108dp" android:viewportWidth="108" android:viewportHeight="108">
    <path android:pathData="M0,0 H108 V108 H0 Z">
        <aapt:attr name="android:fillColor">
            <gradient android:type="linear" android:startX="0" android:startY="0" android:endX="108" android:endY="108"
                android:startColor="{BG_TOP}" android:endColor="{BG_BOTTOM}" />
        </aapt:attr>
    </path>
</vector>
'''
mono_paths = '\n'.join(f'        <path android:pathData="{d}" android:fillColor="#FFFFFF" android:fillAlpha="{0.35 if i == 0 else 1.0}" />'
                       for i, (d, *_rest) in enumerate(SHAPES))
mono = HDR + f'''<!-- The themed (monochrome) layer of the launcher icon: the foreground's shapes in one colour. -->
<vector xmlns:android="http://schemas.android.com/apk/res/android"
    android:width="108dp" android:height="108dp" android:viewportWidth="108" android:viewportHeight="108">
{mono_paths}
</vector>
'''
icon = HDR + '''<adaptive-icon xmlns:android="http://schemas.android.com/apk/res/android">
    <background android:drawable="@drawable/ic_launcher_background" />
    <foreground android:drawable="@drawable/ic_launcher_foreground" />
    <monochrome android:drawable="@drawable/ic_launcher_monochrome" />
</adaptive-icon>
'''
files = {'drawable/ic_launcher_foreground.xml': fg, 'drawable/ic_launcher_background.xml': bg,
         'drawable/ic_launcher_monochrome.xml': mono, 'mipmap-anydpi-v26/ic_launcher.xml': icon}
for name, text in files.items():
    os.makedirs(os.path.dirname(os.path.join(res, name)), exist_ok=True)
    open(os.path.join(res, name), 'w').write(text)

svg_shapes = []
for d, fill, alpha, stroke, width in SHAPES:
    s = f'<path d="{d}" fill="{fill}" fill-opacity="{alpha}"'
    if stroke:
        s += f' stroke="{stroke}" stroke-width="{width}"'
    svg_shapes.append(s + '/>')
svg = f'''<svg xmlns="http://www.w3.org/2000/svg" width="432" height="432" viewBox="0 0 108 108">
<defs><linearGradient id="g" x1="0" y1="0" x2="1" y2="1"><stop offset="0" stop-color="{BG_TOP}"/><stop offset="1" stop-color="{BG_BOTTOM}"/></linearGradient>
<clipPath id="c"><circle cx="54" cy="54" r="42"/></clipPath></defs>
<g clip-path="url(#c)"><rect width="108" height="108" fill="url(#g)"/>{''.join(svg_shapes)}</g>
</svg>'''
open(preview, 'w').write(svg)
