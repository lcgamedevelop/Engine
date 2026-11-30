"""Build a portable review from actual screenshots, receipts and performance samples."""
import argparse
import base64
from collections import Counter
import html
from io import BytesIO
import json
from pathlib import Path

from PIL import Image

PROJECT=Path(__file__).resolve().parents[1]


def escape(value):
    return html.escape(str(value),quote=True)


def preview(path):
    with Image.open(path) as source:
        image=source.convert("RGB")
        image.thumbnail((960,540))
        stream=BytesIO()
        image.save(stream,format="JPEG",quality=83,optimize=True)
    return "data:image/jpeg;base64,"+base64.b64encode(stream.getvalue()).decode()


def table(headers,rows):
    return '<div class="table"><table><thead><tr>'+''.join('<th>'+escape(v)+'</th>' for v in headers)+\
        '</tr></thead><tbody>'+''.join('<tr>'+''.join('<td data-label="'+escape(headers[i])+'">'+escape(v)+'</td>' for i,v in enumerate(row))+'</tr>' for row in rows)+'</tbody></table></div>'


def value(sample,key,unit=1):
    data=sample.get("plots",{}).get(key,{})
    return round(data["mean"]/unit,3) if data.get("count",0) else "unavailable"


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--visual",type=Path,required=True)
    parser.add_argument("--include-visual",type=Path,action="append",default=[])
    parser.add_argument("--compare-visual",type=Path)
    parser.add_argument("--performance",type=Path)
    parser.add_argument("--include-performance",type=Path,action="append",default=[])
    parser.add_argument("--baseline-performance",type=Path)
    args=parser.parse_args()
    visual=args.visual.resolve()
    result=json.loads((visual/"result.json").read_text())
    visual_cases=[(visual,case) for case in result["cases"]]
    included={case['case']['id'] for _,case in visual_cases}
    for source in args.include_visual:
        extra=json.loads((source/"result.json").read_text())
        visual_cases.extend((source.resolve(),case) for case in extra["cases"] if case['case']['id'] not in included)
        included.update(case['case']['id'] for case in extra['cases'])
    previous={}
    if args.compare_visual:
        old=json.loads((args.compare_visual/"result.json").read_text())
        previous={c["case"]["id"]:c for c in old["cases"]}
    counts=Counter(c["status"] for _,c in visual_cases)
    body='<h1>Render Lab / Effect comparisons</h1><p>Real Metal screenshots; fixed cameras; off → on → disabled again.</p>'
    body+='<p>'+escape(', '.join(f'{k}: {v}' for k,v in counts.items()))+'</p>'
    body+='<p>Automated checks detect missing effects, unexpected image changes, black frames and incomplete restoration. A green check is evidence of the stated contract; it is not proof of physical rendering accuracy.</p>'
    review_path=visual/'visual-review.json'
    if review_path.exists():
        review=json.loads(review_path.read_text())
        body+='<h2>Visual review and measurement notes</h2>'
        for finding in review['observations']:
            body+='<p class="warning"><strong>'+escape(finding['case'])+'</strong>: '+escape(finding['text'])+'</p>'
        body+='<p>'+escape(review['provenance'])+'</p>'
    body+='<label><input id="issues" type="checkbox"> Show issues only</label> <label>Filter <input id="filter" type="search" placeholder="Case name"></label>'
    for visual_root,entry in visual_cases:
        case=entry["case"]
        status=entry["status"]
        body+=f'<details class="case {escape(status)}" data-status="{escape(status)}" data-name="{escape(case["id"].lower())}"><summary>{escape(case["id"])} · {escape(status)}</summary>'
        body+='<p>Expectation: '+escape(case['expectation'])+' · Position '+escape(case['position'])+' · Target '+escape(case['target'])+'</p>'
        if case.get('note'):body+='<p>'+escape(case['note'])+'</p>'
        if case['id'] in previous:
            old=next((p for p in previous[case['id']]['phases'] if p['phase']=='on'),None)
            current=next((p for p in entry['phases'] if p['phase']=='on'),None)
            if old and current:
                body+='<p>Before / current: '+escape(args.compare_visual.name)+' / '+escape(visual_root.name)+'</p><div class="pictures comparison">'
                for title,root,p in [('Before',args.compare_visual,old),('Current',visual_root,current)]:
                    body+='<figure><figcaption>'+title+'</figcaption><img loading="lazy" src="'+preview(root/p['capture']['archivePath'])+'" alt="'+escape(case['id']+' '+title)+'"></figure>'
                body+='</div>'
        for issue in entry["issues"]:
            body+='<p class="warning">'+escape(issue)+'</p>'
        body+='<div class="pictures">'
        for phase in entry["phases"]:
            path=visual_root/phase["capture"]["archivePath"]
            frame=phase["capture"]["frame"]
            body+='<figure><figcaption>'+escape(phase['phase'])+'</figcaption><img loading="lazy" src="'+preview(path)+'" alt="'+escape(case['id']+' '+phase['phase'])+'"><p>Submission '+escape(frame['submissionId'])+' · '+escape(frame['meshDraws'])+' mesh draws</p></figure>'
        body+='</div>'
        rows=[]
        for phase in entry['phases']:
            stats=phase['state']['submissions']
            main=next((v for v in stats['views'] if v['viewId']==113),{})
            rows.append([phase['phase'],main.get('drawCalls','—'),main.get('directInstanceBatches','—'),main.get('indirectBatches','—'),main.get('directInstances','—'),main.get('directTriangles','—'),main.get('culledMeshes','—')])
        body+=table(['Phase','Main draws','Instance batches','Indirect batches','Direct instances','Direct triangles','Culled meshes'],rows)
        body+='<p>Pixel difference: '+escape(entry.get('effectDifference','unavailable'))+'</p><p>Restoration difference: '+escape(entry.get('restoreDifference','unavailable'))+'</p></details>'
    body+='<h2>Coverage gaps and blocked checks</h2><ul>'
    for gap in result.get('gaps',[]):
        body+='<li><strong>'+escape(gap['feature'])+'</strong>: '+escape(gap['reason'])+'</li>'
    body+='</ul>'
    if args.performance:
        perf=json.loads((args.performance/'result.json').read_text())
        for source in args.include_performance:
            extra=json.loads((source/'result.json').read_text())
            perf['cases'].extend(extra['cases'])
            perf['rawDirectory']+=' | '+extra['rawDirectory']
        if args.baseline_performance:
            baseline=json.loads((args.baseline_performance/'result.json').read_text())
            old_samples={(c['case']['id'],s['mode']):s for c in baseline['cases'] for s in c['samples']}
            body+='<h2>Same-camera before / after</h2><p>Baseline '+escape(args.baseline_performance.name)+'; current '+escape(args.performance.name)+'. Full-resolution textures, camera and lighting are preserved.</p>'
            rows=[]
            for c in perf['cases']:
                for sample in c['samples']:
                    before=old_samples.get((c['case']['id'],sample['mode']))
                    if not before:continue
                    for label,s in [('Before',before),('Current',sample)]:
                        rss=s.get('rssBytes') or {}
                        rows.append([c['case']['id'],label,round(s['frameMs']['p50'],3),round(s['frameMs']['p95'],3),value(s,'Bgfx.gpuFrameMs'),value(s,'Bgfx.drawCalls'),round(rss['max']/1048576,1) if 'max' in rss else 'unavailable',value(s,'Bgfx.renderTargetEstimatedBytes',1048576)])
            body+=table(['Case','Build','Frame P50 ms','P95 ms','GPU span mean ms','Draws mean','RSS peak MiB','RT est. MiB'],rows)
        body+='<h2>Warmed rendering performance</h2><p>Timed captures exclude screenshot readback, import, builds and offline analysis. Numbers below are observations from short representative samples on this machine.</p>'
        body+='<p>Capture status: '+escape(perf['status'])+' · Raw traces and exports: '+escape(perf['rawDirectory'])+'</p>'
        for c in perf['cases']:
            body+='<h3>'+escape(c['case']['id'])+'</h3>'
            for issue in c['issues']:body+='<p class="warning">'+escape(issue)+'</p>'
            rows=[]
            resources=[]
            for sample in c['samples']:
                frame=sample.get('frameMs',{})
                rss=sample.get('rssBytes') or {}
                rows.append([sample['mode'],frame.get('count','—'),*(round(frame[k],3) if k in frame else "unavailable" for k in ["p50","p95","p99"]),value(sample,'Bgfx.gpuFrameMs'),value(sample,'Bgfx.drawCalls'),value(sample,'Bgfx.computeCalls'),value(sample,'Bgfx.triangles')])
                resources.append([sample['mode'],round(rss['max']/1048576,1) if 'max' in rss else 'unavailable',value(sample,'Bgfx.textureEstimatedBytes',1048576),value(sample,'Bgfx.renderTargetEstimatedBytes',1048576),value(sample,'Bgfx.gpuResidentBytes',1048576),value(sample,'Bgfx.textures'),value(sample,'Bgfx.vertexBuffers'),value(sample,'Bgfx.indexBuffers')])
            body+=table(['Mode','Frames','Frame P50 ms','P95 ms','P99 ms','GPU span mean ms','Draws mean','Computes mean','Triangles mean'],rows)
            body+=table(['Mode','RSS peak MiB','Texture est. MiB','RT est. MiB','GPU reported MiB','Textures','VBs','IBs'],resources)
        body+='<p>RSS includes the editor and project. Estimated texture/RT bytes overlap; never add them as total memory. GPU spans are backend-reported command-buffer start/end intervals and may overlap across pipelined frames; do not interpret them as exclusive shader work or divide frame throughput by them. A missing GPU time or memory field means unavailable, not zero. BGFX primitive counts for indirect draws are not a GPU post-culling visibility measurement.</p>'
    body+='<p>Full PNGs and machine-readable settings, frame identities, native counts and receipts are retained beside this file. Embedded JPEG previews make this report portable.</p>'
    css='''body{font:16px/1.55 system-ui,sans-serif;max-width:1500px;margin:24px auto;padding:0 16px;color:#20242a;background:#f4f6f8}h1{font-size:1.65rem}summary{cursor:pointer;font-weight:650;padding:12px}details{margin:14px 0;background:white;border:1px solid #c8d0d9;border-radius:8px}details>p,details>.table{margin:12px}details.needs_review,details.failed{border-color:#b65d2c}.warning{color:#8f3b14}.pictures{display:grid;grid-template-columns:repeat(3,minmax(0,1fr));gap:8px;padding:12px}figure{margin:0;min-width:0}figure p{font-size:12px;margin:4px 0}figcaption{font-weight:650}img{width:100%;height:auto;display:block}.table{overflow:auto}table{border-collapse:collapse;font-size:13px;white-space:nowrap;width:100%}td,th{padding:7px;text-align:left;border-bottom:1px solid #d2d8de}input{font:inherit;max-width:180px}p,li{overflow-wrap:anywhere}@media(max-width:700px){.pictures{grid-template-columns:1fr}body{padding:0 10px}h1{font-size:1.35rem}}@media(prefers-color-scheme:dark){body{background:#16191d;color:#e4e9ef}details{background:#20252b;border-color:#596571}td,th{border-color:#596571}.warning{color:#ffbf8d}}'''
    script='''const issues=document.querySelector('#issues'),filter=document.querySelector('#filter');function refresh(){for(const c of document.querySelectorAll('.case'))c.hidden=(issues.checked&&c.dataset.status==='passed')||!c.dataset.name.includes(filter.value.toLowerCase());}issues.onchange=refresh;filter.oninput=refresh;'''
    css+='''.comparison{grid-template-columns:repeat(2,minmax(0,1fr))}@media(max-width:600px){.comparison{grid-template-columns:1fr}.table{overflow:visible}table,tbody,tr,td{display:block;white-space:normal}thead{display:none}tr{border-bottom:2px solid #89939f;margin-bottom:12px}td:before{content:attr(data-label)": ";font-weight:650}}'''
    document='<!doctype html><html lang="en"><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>Render Lab review</title><style>'+css+'</style><body>'+body+'<script>'+script+'</script></body></html>'
    output=visual/'review.html'
    output.write_text(document)
    print(f"Self-contained report: {output} ({output.stat().st_size} bytes)")


if __name__=='__main__':
    main()
