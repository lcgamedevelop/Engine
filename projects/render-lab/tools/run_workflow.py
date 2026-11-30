"""Launch the existing Release editor and run this project's MCP workflow."""
import argparse
from pathlib import Path
import subprocess
import sys
import time

PROJECT=Path(__file__).resolve().parents[1]
ROOT=PROJECT.parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from record_storage import record_path


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--editor",type=Path,default=ROOT/"output/macos/arm64/release/editor/editor_app")
    parser.add_argument("--server",type=Path,default=ROOT/"build/ninja-engine-test-release/mcp_app")
    parser.add_argument("--import-timeout",type=float,default=300)
    parser.add_argument("--bake-environment",action="store_true")
    args=parser.parse_args()
    cache=record_path("records/logs/render-lab/session-files")
    cache.mkdir(exist_ok=True)
    log_path=cache/f"editor-{time.time_ns()}.log"
    runtime=record_path("records/logs/render-lab/runtime")
    with log_path.open("w") as log:
        editor=subprocess.Popen([str(args.editor),"--project",str(PROJECT),"--runtime-dir",str(runtime),
                                 "--width","1280","--height","720"],stdout=log,stderr=subprocess.STDOUT)
    (cache/"editor.pid").write_text(str(editor.pid)+"\n")
    print(f"Editor log: {log_path}",flush=True)
    try:
        deadline=time.monotonic()+args.import_timeout
        while True:
            text=log_path.read_text(errors="replace")
            if "Editor ready; waiting for MCP start_project" in text:
                break
            if editor.poll() is not None:
                raise RuntimeError(f"Editor exited before becoming ready: {log_path}")
            if time.monotonic()>=deadline:
                raise RuntimeError(f"Editor import timed out; inspect {log_path}")
            time.sleep(.5)
        if args.bake_environment:
            subprocess.run([sys.executable,str(PROJECT/"tools/bake_environment.py"),"--server",str(args.server),"--runtime-dir",str(runtime)],check=True)
        result=subprocess.run([sys.executable,str(PROJECT/"tests/workflow_test.py"),
                               "--server",str(args.server),"--runtime-dir",str(runtime),"--close-editor"])
        editor.wait(timeout=45)
        return result.returncode
    finally:
        if editor.poll() is None:
            editor.terminate()
            try:
                editor.wait(timeout=15)
            except subprocess.TimeoutExpired:
                editor.kill()
                editor.wait()

if __name__=="__main__":
    raise SystemExit(main())
