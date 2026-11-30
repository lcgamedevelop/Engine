"""Run scene comparisons and warmed performance samples in an owned Release editor."""
import argparse
from datetime import datetime,timezone
import json
from pathlib import Path
import re
import subprocess
import sys
import time
import uuid

PROJECT=Path(__file__).resolve().parents[1]
ROOT=PROJECT.parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from record_storage import record_path, record_root

sys.path.insert(0,str(ROOT/'scripts'))
from editor_mcp_session import EditorMcpSession


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--editor',type=Path,default=ROOT/'output/macos/arm64/release/editor/editor_app')
    parser.add_argument('--server',type=Path,default=ROOT/'build/ninja-engine-test-release/mcp_app')
    parser.add_argument('--seconds',type=int,default=6)
    parser.add_argument('--unprofiled',action='store_true')
    parser.add_argument('--performance-cases',help='Comma-separated performance case IDs')
    parser.add_argument('--skip-performance',action='store_true')
    parser.add_argument('--only',help='Comma-separated visual case IDs')
    parser.add_argument('--resume',type=Path,help='Continue a visual archive; complete cases are preserved')
    parser.add_argument('--retry',help='Comma-separated complete visual cases to repeat after a repair')
    parser.add_argument('--native-resolution', type=int, nargs=2, metavar=('WIDTH','HEIGHT'))
    parser.add_argument('--shadow-atlas-size',type=int,choices=[512,1024,2048,4096,8192])
    parser.add_argument('--performance-on-only',action='store_true')
    parser.add_argument("--performance-cases-file",type=Path)
    args=parser.parse_args()
    record_root()
    label=datetime.now(timezone.utc).strftime('%Y%m%dT%H%M%SZ')+'-'+uuid.uuid4().hex[:6]
    archive=record_path("records/validation/render-lab/render-runs")/label
    archive.mkdir(parents=True)
    runtime=archive/'runtime'
    log=archive/'editor.log'
    record={'started':label,'window':[960,540],'runtime':str(runtime),'visualExitCode':None,'performanceExitCode':None}
    pacing=PROJECT/'settings/editor-settings.toml'
    previous_pacing=pacing.read_text() if pacing.exists() else None
    (archive/'editor-pacing-original.toml').write_text(previous_pacing or '')
    parallel=PROJECT/'settings/runtime-parallel.toml'
    previous_parallel=None
    editor=None
    try:
        if args.shadow_atlas_size:
            previous_parallel=parallel.read_bytes()
            (archive/'runtime-parallel-original.toml').write_bytes(previous_parallel)
            updated,count=re.subn(r'^shadow_atlas_size\s*=\s*\d+$',
                f'shadow_atlas_size = {args.shadow_atlas_size}',previous_parallel.decode(),flags=re.M)
            if count!=1:
                raise RuntimeError('The scene profile must have one common shadow atlas setting')
            parallel.write_text(updated)
            (archive/'runtime-parallel-sampled.toml').write_text(updated)
            record['shadowAtlasSize']=args.shadow_atlas_size
        pacing.write_text('[common]\ntarget_frame_rate = -1\n')
        with log.open('w') as stream:
            editor=subprocess.Popen([str(args.editor),'--project',str(PROJECT),'--runtime-dir',str(runtime),
                                     '--width','960','--height','540'],stdout=stream,stderr=subprocess.STDOUT)
        record['pid']=editor.pid
        deadline=time.monotonic()+300
        while 'Editor ready; waiting for MCP start_project' not in log.read_text(errors='replace'):
            if editor.poll() is not None:raise RuntimeError('Editor exited before initialization; inspect editor.log')
            if time.monotonic()>deadline:raise RuntimeError('Editor initialization timed out; inspect editor.log')
            time.sleep(.5)
        if args.native_resolution:
            sys.path.insert(0,str(PROJECT/'tests'))
            from render_suite import Suite, wait_for
            width, height=args.native_resolution
            with EditorMcpSession(args.server,PROJECT,runtime,archive/'resolution-receipts.jsonl') as session:
                suite=Suite(session,archive)
                selected=suite.native(actions=[{'op':'resolution','width':width,'height':height}])
                record['selectedDisplayMode']=selected['selectedDisplayMode']
                actual=wait_for('native framebuffer size',suite.native,
                    lambda state:state['render']['size']==[width,height],30)
                record['window']=[actual['window']['logicalWidth'],actual['window']['logicalHeight']]
                record['framebuffer']=actual['render']['size']
                record['windowMode']=actual['windowMode']
                print(f"Native framebuffer {width} x {height}",flush=True)

        visual=args.resume.resolve() if args.resume else record_path("records/validation/render-lab/render-suite")/label
        cmd=[sys.executable,str(PROJECT/'tests/render_suite.py'),'--server',str(args.server),'--runtime-dir',str(runtime),
             '--resume' if args.resume else '--output',str(visual)]
        if args.only:cmd+=['--only',args.only]
        if args.retry:cmd+=['--retry',args.retry]
        record['visualExitCode']=subprocess.run(cmd).returncode
        record['visual']=str(visual)
        state=json.loads((visual/'result.json').read_text())
        if any(c['status']=='failed' for c in state['cases']) or not state.get('ended'):
            raise RuntimeError('A rendering case failed; repair it and resume this archive before continuing')
        perf=None
        if not args.skip_performance and editor.poll() is None:
            performance=[sys.executable,str(PROJECT/'tests/render_performance.py'),
                         '--server',str(args.server),'--runtime-dir',str(runtime),
                         '--pid',str(editor.pid),'--seconds',str(args.seconds)]
            if args.performance_cases:performance+=['--only',args.performance_cases]
            if args.unprofiled:performance+=['--unprofiled']
            if args.performance_on_only:performance+=['--on-only']
            if args.performance_cases_file:performance+=['--cases-file',str(args.performance_cases_file)]
            if args.native_resolution:
                performance+=['--require-resolution',*map(str,args.native_resolution)]
            record['performanceExitCode']=subprocess.run(performance).returncode
            if record['performanceExitCode'] != 0:
                raise RuntimeError('Performance capture or analysis failed; preserve the trace and repair it before continuing')
            marker=record_path("records/logs/render-lab/session-files/latest-render-performance.txt")
            if not marker.exists():
                raise RuntimeError('Performance capture completed without an archive receipt')
            perf=Path(marker.read_text().strip())
            record['performance']=str(perf)
            performance_result=json.loads((perf/'result.json').read_text())
            report=Path(performance_result['report'])
            if not report.is_file():
                raise RuntimeError('The localized performance report is missing')
            record['performanceReport']=str(report)
            print(f'Performance report: {report}',flush=True)
        if (visual/'result.json').exists():
            cmd=[sys.executable,str(PROJECT/'tools/build_render_report.py'),'--visual',str(visual)]
            if perf:cmd+=['--performance',str(perf)]
            subprocess.run(cmd,check=True)
    except Exception as error:
        record['error']=str(error)
        raise
    finally:
        if editor is not None and editor.poll() is None:
            try:
                with EditorMcpSession(args.server,PROJECT,runtime,archive/'close-receipts.jsonl',timeout=15) as session:
                    session.call('close_editor',{'delayMs':500})
                editor.wait(timeout=30)
            except (OSError,ValueError,RuntimeError,subprocess.TimeoutExpired):
                editor.terminate()
                try:editor.wait(timeout=15)
                except subprocess.TimeoutExpired:
                    editor.kill();editor.wait()
        record['editorExitCode']=editor.returncode if editor is not None else None
        if previous_pacing is None:pacing.unlink(missing_ok=True)
        else:pacing.write_text(previous_pacing)
        if previous_parallel is not None:parallel.write_bytes(previous_parallel)
        (archive/'run.json').write_text(json.dumps(record,indent=2)+'\n')
        print(f'Run archive: {archive}',flush=True)
    return 0 if record['visualExitCode']==0 and record['performanceExitCode'] in [None,0] else 1


if __name__=='__main__':
    raise SystemExit(main())
