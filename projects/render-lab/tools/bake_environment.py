"""Bake the original Bistro HDR through the editor's existing scene-bake MCP plugin."""
import argparse
from datetime import datetime, timezone
import json
from pathlib import Path
import sys
import time

PROJECT = Path(__file__).resolve().parents[1]
ROOT = PROJECT.parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from record_storage import record_path

sys.path.insert(0, str(ROOT / "scripts"))
from editor_mcp_session import EditorMcpSession


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server", type=Path, default=ROOT / "build/ninja-engine-test-release/mcp_app")
    parser.add_argument("--runtime-dir", type=Path)
    args = parser.parse_args()
    archive = record_path("records/validation/render-lab/environment") / datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ")
    archive.mkdir(parents=True, exist_ok=False)
    results = []
    compensation = json.loads((PROJECT / "cache/hdr-normalization.json").read_text())["intensityCompensation"]
    with EditorMcpSession(args.server, PROJECT, args.runtime_dir or record_path("records/logs/render-lab/runtime"), archive / "receipts.jsonl", timeout=180) as session:
        for part in ["exterior", "interior"]:
            scene = f"scenes/{part}.scene"
            session.call("open_scene_preview", {"path": scene})
            accepted = session.call("bake_scene", {"scene": scene, "environment": "textures/bistro/san-giuseppe-bridge.hdr",
                "effects": ["ibl"], "resolution": 256, "samples": 256, "lutSize": 256})
            job = accepted["job"]
            print(f"Baking {part} environment: {job}", flush=True)
            deadline = time.monotonic() + 600
            while True:
                state = session.call("get_scene_bake", {"job": job})
                if state["state"] == "complete":
                    break
                if state["state"] in {"failed", "cancelled"} or time.monotonic() > deadline:
                    raise RuntimeError("Environment bake did not complete: " + json.dumps(state))
                time.sleep(0.5)
            scene_data = session.call("get_scene")
            sun = next(node for node in scene_data["scene"]["nodes"] if node["name"] == "Sun")
            session.call("set_render_settings", {"iblEnabled": True, "atmosphereEnabled": True,
                                                  "iblIntensity": (1.0 if part == "exterior" else 0.3) * compensation,
                                                  "atmosphereSunNodeId": sun["nodeId"]})
            preview = session.call("get_scene_preview")
            session.call("save_scene", {"sceneId": scene_data["scene"]["sceneId"], "path": scene})
            results.append({"scene": scene, "bake": state, "preview": preview})
            (archive / "result.json").write_text(json.dumps(results, indent=2) + "\n")
            print(f"Published {part} environment", flush=True)
        session.call("close_scene_preview")
    print(f"Environment archive: {archive}", flush=True)


if __name__ == "__main__":
    main()
