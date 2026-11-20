"""Render real, possibly truncated WHP call stacks; no inferred stack scanning."""
import argparse
from bisect import bisect_right
from collections import Counter
import csv
import hashlib
import html
import importlib.util
import json
from pathlib import Path
import re

spec = importlib.util.spec_from_file_location("jit_profile", Path(__file__).with_name("analyze-whp-jit-profile.py"))
jit = importlib.util.module_from_spec(spec)
spec.loader.exec_module(jit)


def aggregate(samples, map_path, jit_path, first=7300, last=10950):
    symbols, addresses, text_end = jit.read_linker_map(map_path)
    index = jit.CodeIndex(jit.load_manifest(jit_path))
    folded, stops, self_time, inclusive, depths = (Counter() for _ in range(5))
    frames = []
    with samples.open(encoding="utf-8") as source:
        base = int(re.search(r"image_base=(0x[0-9a-f]+)", source.readline())[1], 16)
        reader = csv.DictReader(source)
        if not {"stack_stop", "stack_rips"}.issubset(reader.fieldnames or ()):
            raise ValueError("input has no captured call stacks")
        for row in reader:
            frame = int(row["frame"])
            if not first <= frame < last:
                continue
            pcs = [int(value, 16) for value in row["stack_rips"].split(";")]
            if not pcs or pcs[0] != int(row["rip"], 16):
                raise ValueError("stack top does not match sampled RIP")
            timestamp = int(row["unix_ns"])
            def resolve(pc, caller):
                # Saved caller PCs name the instruction following CALL. Attribute
                # to that call site rather than a neighboring function boundary.
                pc -= bool(caller)
                rva = pc - base
                if 0x1000 <= rva < text_end:
                    n = bisect_right(addresses, rva) - 1
                    return symbols[addresses[n]] if n >= 0 else "[unmapped executable]"
                record, error = index.resolve(pc, timestamp)
                if record:
                    return f"{jit.backend(record)} guest 0x{record.guest_eip:08x} / {jit.phase(record, pc-record.start)}"
                return f"[unresolved: {error}]"
            names = [resolve(pc, n > 0) for n, pc in enumerate(pcs)]
            stop = row["stack_stop"]
            chain = tuple(reversed(names))
            if stop != "root":
                chain = (f"[truncated: {stop}]",) + chain
            folded[chain] += 1
            stops[stop] += 1
            self_time[names[0]] += 1
            inclusive.update(set(names))
            depths[len(names)] += 1
            frames.append(frame)
    if not frames:
        raise ValueError("no selected stack samples")
    total = sum(folded.values())
    rows = lambda counter: [dict(name=name, samples=count, percent=round(count*100/total, 3))
                            for name, count in counter.most_common()]
    return folded, dict(samples=total, frames=[min(frames), max(frames)],
        kind="WHP resident wall-time cancellation samples; not on-core CPU time",
        stop_reasons=dict(stops), stack_depths=dict(sorted(depths.items())),
        self=rows(self_time), inclusive=rows(inclusive))


def render(folded, output):
    root = dict(name="Sampled resident execution", count=0, children={})
    for chain, count in folded.items():
        node = root
        node["count"] += count
        for name in chain:
            node = node["children"].setdefault(name, dict(name=name, count=0, children={}))
            node["count"] += count
    boxes = []
    def layout(node, x, depth):
        width = 1560 * node["count"] / root["count"]
        boxes.append((node["name"], node["count"], x, depth, width))
        child_x = x
        for name, child in sorted(node["children"].items()):
            layout(child, child_x, depth+1)
            child_x += 1560 * child["count"] / root["count"]
    layout(root, 20, 0)
    max_depth = max(box[3] for box in boxes)
    height = 145 + (max_depth+1)*22
    svg = [f'<svg xmlns="http://www.w3.org/2000/svg" width="1600" height="{height}" viewBox="0 0 1600 {height}">',
        '<rect width="100%" height="100%" fill="#faf8f3"/>',
        '<style>.frame{cursor:pointer}.frame:hover rect{stroke:#24384a;stroke-width:1.2}</style>',
        '<g font-family="Segoe UI,Arial,sans-serif" fill="#18232d">',
        '<text x="20" y="30" font-size="21">Deus Ex gameplay — captured WHP call stacks</text>',
        f'<text x="20" y="54" font-size="13">{root["count"]:,} wall-time cancellation samples · width = sample count · callers below callees</text>',
        '<text x="20" y="75" font-size="12">Truncated roots are explicit. Generated-code frames have no inferred callers. Hover for names/counts; horizontal position is not time.</text>']
    svg += ['<text x="1340" y="30" font-size="13" onclick="zoomReset()" style="cursor:pointer">Reset zoom</text>',
            '<foreignObject x="1350" y="40" width="230" height="30"><input xmlns="http://www.w3.org/1999/xhtml" aria-label="Search function" placeholder="Search function" oninput="searchFrames(this.value)" style="width:210px"/></foreignObject>']
    for name, count, x, depth, width in boxes:
        if width < .15:
            continue
        y = 100+(max_depth-depth)*22
        digest = hashlib.sha256(name.encode()).digest()
        color = '#aeb9c2' if name.startswith('[') else f'hsl({18+digest[0]%40},78%,{66+digest[1]%15}%)'
        title = html.escape(f'{name} | {count:,} samples ({100*count/root["count"]:.2f}%)')
        svg.append(f'<g class="frame" data-x="{x}" data-width="{width}" data-depth="{depth}" data-name="{html.escape(name, quote=True)}" onclick="zoomFrame(this)"><title>{title}</title><rect x="{x:.3f}" y="{y}" width="{max(width-.5, .1):.3f}" height="21" fill="{color}" stroke="#faf8f3" stroke-width=".4"/>')
        chars = int((width-8)/6.3)
        if chars >= 4:
            label = name if len(name) <= chars else name[:chars-1]+'…'
            svg.append(f'<text x="{x+4:.3f}" y="{y+15}" font-size="11">{html.escape(label)}</text>')
        svg.append('</g>')
    svg.append('</g>')
    svg.append("""<script><![CDATA[
const frames=Array.from(document.querySelectorAll('.frame'));
function applyZoom(start,width,depth){
 for(const f of frames){
  const x=+f.dataset.x,w=+f.dataset.width,d=+f.dataset.depth;
  const ancestor=d<depth && x<=start+.01 && x+w>=start+width-.01;
  const child=d>=depth && x>=start-.01 && x+w<=start+width+.01;
  f.style.display=(ancestor||child)?'':'none';if(!ancestor&&!child)continue;
  const nx=ancestor?20:20+(x-start)*1560/width,nw=ancestor?1560:w*1560/width;
  const r=f.querySelector('rect');r.setAttribute('x',nx);r.setAttribute('width',Math.max(.1,nw-.5));
  let t=f.querySelector('text');if(!t){t=document.createElementNS('http://www.w3.org/2000/svg','text');t.setAttribute('font-size','11');t.setAttribute('y',+r.getAttribute('y')+15);f.appendChild(t);}
  t.setAttribute('x',nx+4);const n=Math.floor((nw-8)/6.3),name=f.dataset.name;
  t.textContent=n<4?'':name.length<=n?name:name.slice(0,n-1)+'…';
 }
}
function zoomFrame(frame){applyZoom(+frame.dataset.x,+frame.dataset.width,+frame.dataset.depth);}
function zoomReset(){applyZoom(20,1560,0);}
function searchFrames(q){for(const f of frames){const r=f.querySelector('rect');if(!r.dataset.original)r.dataset.original=r.getAttribute('fill');r.setAttribute('fill',q&&f.dataset.name.toLowerCase().includes(q.toLowerCase())?'#ca71e8':r.dataset.original);}}
]]></script></svg>""")
    output.write_text('\n'.join(svg), encoding='utf-8')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('samples', type=Path)
    parser.add_argument('--map', required=True, type=Path)
    parser.add_argument('--jit', required=True, type=Path)
    parser.add_argument('--output', required=True, type=Path)
    parser.add_argument('--first', type=int, default=7300)
    parser.add_argument('--last', type=int, default=10950)
    args = parser.parse_args()
    folded, report = aggregate(args.samples, args.map, args.jit, args.first, args.last)
    render(folded, args.output)
    args.output.with_suffix('.html').write_text('<!doctype html><meta charset="utf-8"><title>Deus Ex gameplay flame graph</title><style>body{margin:0;background:#faf8f3}svg{width:100%;height:auto}</style>'+args.output.read_text(encoding='utf-8'), encoding='utf-8')
    args.output.with_suffix('.json').write_text(json.dumps(report, indent=2), encoding='utf-8')
    args.output.with_suffix('.folded').write_text(''.join(';'.join(s.replace(';', ',') for s in chain)+f' {count}\n'
        for chain, count in sorted(folded.items())), encoding='utf-8')
    print(json.dumps({k: report[k] for k in ('samples','frames','stop_reasons','stack_depths')}, indent=2))


if __name__ == '__main__':
    main()
