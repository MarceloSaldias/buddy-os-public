#!/usr/bin/env python3
"""Draws the JSON from `face_sim sheet` as an HTML contact sheet (one SVG per frame).

Only the eye objects are drawn (eye, black brow, black lower lid, black cheek), with the
same z-order and integer geometry that buddy_ui_pebble.c hands to LVGL.
"""
import json
import sys

PAL = [("#F4F0E6", "#D8D0BF"), ("#F7D9BD", "#D49D74"), ("#FFD9B0", "#D89362"),
       ("#6C675D", "#47433C"), ("#B4AC9E", "#857F74"), ("#EEF6F1", "#A9D2C0")]


def frame(f, n):
    top, bot = PAL[f["pal"]]
    out = [f'<figure><svg viewBox="0 60 480 360" width="240" height="180">',
           f'<defs><linearGradient id="g{n}" x1="0" y1="0" x2="0" y2="1">'
           f'<stop offset="0" stop-color="{top}"/><stop offset="1" stop-color="{bot}"/></linearGradient></defs>',
           '<rect x="0" y="0" width="480" height="480" rx="72" fill="#000"/>']
    for e in f["eyes"]:
        out.append(f'<rect x="{e["x"]}" y="{e["y"]}" width="{e["w"]}" height="{e["h"]}" rx="{e["r"]}" fill="url(#g{n})"/>')
        if e["brow"]:
            cx, cy = e["bx"] + e["bw"] / 2, e["by"] + e["bh"] / 2
            out.append(f'<rect x="{e["bx"]}" y="{e["by"]}" width="{e["bw"]}" height="{e["bh"]}" fill="#000" '
                       f'transform="rotate({e["brot"] / 10} {cx} {cy})"/>')
        if e["lid"]:
            out.append(f'<rect x="{e["lx"]}" y="{e["ly"]}" width="{e["lw"]}" height="{e["lh"]}" fill="#000"/>')
        if e["mask"] and not f["sleep"]:
            out.append(f'<ellipse cx="{e["mx"] + e["mw"] / 2}" cy="{e["my"] + e["mh"] / 2}" '
                       f'rx="{e["mw"] / 2}" ry="{e["mh"] / 2}" fill="#000"/>')
    out.append(f'</svg><figcaption>{f["label"]}</figcaption></figure>')
    return "".join(out)


def main():
    data = json.load(sys.stdin)
    n = 0
    parts = ['<!doctype html><meta charset="utf-8"><title>Face sheet</title><style>'
             'body{background:#1b1a17;color:#d8d0bf;font:14px system-ui;margin:16px}'
             'h2{font-weight:600;margin:18px 0 8px}div{display:flex;flex-wrap:wrap;gap:10px}'
             'figure{margin:0}svg{display:block;border-radius:10px}figcaption{text-align:center;padding-top:4px}'
             '</style><h2>Expresiones (pose asentada)</h2><div>']
    for f in data["expr"]:
        parts.append(frame(f, n)); n += 1
    parts.append('</div><h2>Reacciones sobre idle (1/4, 2/4, 3/4 de su duracion)</h2><div>')
    for f in data["react"]:
        parts.append(frame(f, n)); n += 1
    parts.append('</div><h2>Animo lento sobre la cara en reposo</h2><div>')
    for f in data.get("mood", []):
        parts.append(frame(f, n)); n += 1
    parts.append('</div>')
    sys.stdout.write("".join(parts))


if __name__ == "__main__":
    main()
