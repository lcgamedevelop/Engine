"""Export the existing render-suite source paths and camera as typed diagnostic constants."""
import json
from pathlib import Path
import sys

source = Path(__file__).resolve().parents[1] / "render_cases.json"
case = next(c for c in json.loads(source.read_text())["cases"] if c["id"] == "interior-glass")
assert case["on"][0]["value"] == "alpha_blend" and case["off"][0]["value"] == "opaque"
assert case["on"][0]["targets"] == case["off"][0]["targets"]
slots = [(t["child"],t["slot"]) for t in case["on"][0]["targets"]]
assert len(slots) == len(set(slots)) == 573
Path(sys.argv[1]).write_text(
    'export const paths: ReadonlyArray<readonly [string,number]> = '+json.dumps(slots)+';\n'+
    'export const position: [number,number,number] = '+json.dumps(case["position"])+';\n'+
    'export const target: [number,number,number] = '+json.dumps(case["target"])+';\n')
