#!/usr/bin/env python3
"""Regenerate the self-contained shelf recorder SVG from the adjacent CSV."""
import csv
from pathlib import Path

HERE = Path(__file__).resolve().parent
rows = list(csv.DictReader((HERE / "steam-shelf-recorder.csv").open()))
out = ['<svg xmlns="http://www.w3.org/2000/svg" width="760" height="420" viewBox="0 0 760 420" role="img" aria-labelledby="title desc">',
       '<title id="title">Steam shelf recorder packet rates</title>',
       '<desc id="desc">X8 and CMF, ON and OFF, three individual trials each. CMF ON varies substantially. Not physical display fps.</desc>',
       '<rect width="760" height="420" fill="#fff"/>',
       '<g font-family="sans-serif" fill="#17202a">',
       '<text x="20" y="28" font-size="20" font-weight="bold">Steam shelf: recorder packet rate</text>',
       '<text x="20" y="50" font-size="13">30 Nov 2026 · individual trials · not physical display fps</text>']
for tick in range(0, 101, 20):
    x = 165 + tick * 4.8
    out += [f'<path d="M{x} 75V365" stroke="#d9e1e8"/>',
            f'<text x="{x}" y="386" text-anchor="middle" font-size="12">{tick}</text>']
for i, row in enumerate(rows):
    y = 78 + i * 23
    value = float(row["packet_fps"])
    color = "#147d80" if row["arm"] == "ON" else "#596a88"
    label = f'{row["phone"]} {row["arm"]} #{row["trial"]}'
    out += [f'<text x="150" y="{y+14}" text-anchor="end" font-size="13">{label}</text>',
            f'<rect x="165" y="{y}" width="{value*4.8:.2f}" height="17" fill="{color}"/>',
            f'<text x="{172+value*4.8:.2f}" y="{y+13}" font-size="12">{value:.3f}</text>']
out += ['<text x="405" y="408" text-anchor="middle" font-size="13">video packets per second (PTS span)</text>',
        '</g></svg>']
(HERE / "steam-shelf-recorder.svg").write_text("\n".join(out) + "\n")
