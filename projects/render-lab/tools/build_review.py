"""Create a self-contained review page from the original GPU captures and receipts."""
import argparse
import base64
import html
import json
from pathlib import Path
import sys
import subprocess

PROJECT=Path(__file__).resolve().parents[1]
ROOT = PROJECT.parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from record_storage import record_path


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--run",type=Path)
    args=parser.parse_args()
    run=args.run or max((record_path("records/validation/render-lab/workflow")).iterdir(),key=lambda p:p.stat().st_mtime)
    report=json.loads((run/"result.json").read_text())
    cards=[]
    previews=run/"previews"
    previews.mkdir(exist_ok=True)
    captures=report.get("cleanCaptures",[])+report["captures"]
    for index,capture in enumerate(captures):
        original=Path(capture["path"])
        preview=previews/f"{index:02d}.jpg"
        subprocess.run(["sips","-s","format","jpeg","-s","formatOptions","82","-Z","1280",str(original),"--out",str(preview)],
                       stdout=subprocess.DEVNULL,stderr=subprocess.PIPE,check=True)
        encoded=base64.b64encode(preview.read_bytes()).decode("ascii")
        frame=capture["frame"]
        mode=' / UI hidden' if original.name.startswith('clean-') else ''
        caption=f'{capture["case"]} / camera {capture["camera"]["index"]}{mode} / submission {frame["submissionId"]} / {frame["meshDraws"]} mesh draws'
        cards.append(f'<figure data-scene="{html.escape(capture["case"])}"><img loading="lazy" src="data:image/jpeg;base64,{encoded}" alt="{html.escape(caption)}"><figcaption>{html.escape(caption)}<small>{html.escape(capture["content"])}</small></figcaption></figure>')
    status="PASS" if report["passed"] else "FAILED"
    document='''<!doctype html><html lang="en"><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>Render Lab / Workflow Review</title><style>
    :root{color-scheme:light dark;font-family:system-ui,sans-serif}body{margin:0;padding:20px;max-width:1600px;margin:auto;background:light-dark(#f4f6f8,#111820);color:light-dark(#18232c,#edf1f5)}h1{font-size:28px;margin-bottom:6px}p{max-width:850px;line-height:1.6}nav{display:flex;gap:8px;flex-wrap:wrap;margin:20px 0}button{padding:10px 18px;border:1px solid #73818d;border-radius:6px;cursor:pointer;background:transparent;color:inherit}main{display:grid;grid-template-columns:repeat(auto-fit,minmax(min(100%,440px),1fr));gap:18px}figure{margin:0;border:1px solid #73818d;border-radius:8px;overflow:hidden}img{display:block;width:100%;height:auto}figcaption{padding:12px;font-size:14px}small{display:block;opacity:.75;margin-top:6px;line-height:1.5}code{overflow-wrap:anywhere}.result{font-weight:700}details{margin:22px 0}pre{overflow:auto;padding:12px;max-height:400px;white-space:pre-wrap;overflow-wrap:anywhere}[hidden]{display:none!important}
    </style><h1>Render Lab / Workflow Review</h1>'''
    scenes=list(dict.fromkeys(capture['case'] for capture in captures))
    document+=f'<p class="result">{status} · {len(scenes)} scenes · {len(captures)} actual GPU captures</p>'
    if report.get("phase")=="material-restoration":
        document+='<p>Bistro original geometry and original-resolution PBR textures, alpha cutouts, raster glass, HDR environment lighting and project lamps. Glass uses alpha blending: nested refraction, wine absorption and path-traced indirect lighting are not reproduced.</p>'
    else:
        document+='<p>This phase validates native scene preparation and navigation, fixed camera positions, real camera input, capture completion and project restart. Bistro uses its original geometry with neutral PBR. Texture mapping and individual rendering-technique comparisons are pending.</p>'
    filters=[('all','All scenes'),*((scene,scene.title()) for scene in scenes)]
    document+='<nav>'+''.join(f'<button onclick="filterScene(\'{value}\')">{label}</button>' for value,label in filters)+'</nav>'
    document+='<main>'+''.join(cards)+'</main><details><summary>Workflow result and frame identities</summary><pre>'+html.escape(json.dumps(report,indent=2))+'</pre></details>'
    document+='''<script>function filterScene(scene){document.querySelectorAll('figure').forEach(card=>card.hidden=scene!=='all'&&card.dataset.scene!==scene)}</script></html>'''
    (run/"review.html").write_text(document)
    print(run/"review.html")

if __name__=="__main__":
    main()
