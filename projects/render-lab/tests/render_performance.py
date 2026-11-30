"""Warmed paired rendering samples; reuse native counters and the existing Tracy tools."""
from __future__ import annotations

import argparse
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys
import tempfile
import time
import tomllib
import uuid

from render_suite import (PROJECT,ROOT,Suite,EditorMcpSession,camera_pose,write_json,require,execute,wait_for)
sys.path.insert(0, str(ROOT / "scripts"))
from record_storage import record_path



def digest(path):
    h=hashlib.sha256()
    with Path(path).open("rb") as stream:
        for block in iter(lambda:stream.read(1024*1024),b""):
            h.update(block)
    return h.hexdigest()


def git(*args):
    return subprocess.check_output(["git",*args],cwd=ROOT).decode().strip()


def full_effects_evidence(suite, snapshot, samples):
    settings=snapshot['settings']
    required=('aoEnabled','bloomEnabled','hdrEnabled','iblEnabled','filmicTonemap',
              'ssrEnabled','atmosphereEnabled','directionalShadows','meshletCullingEnabled')
    require(all(settings[key] for key in required) and settings['fogMode']!='none',
            'A required full-effects option is disabled')
    render=snapshot['native']['render']
    require(render['msaa']==samples and render['anisotropy'],'The requested sampling settings are inactive')
    vsm=wait_for('active VSM receiver pages',lambda:suite.session.call('get_vsm_status'),
        lambda r:r['state'] in ('ready','budget_limited') and r['readyPages']>0,90)
    rvt=wait_for('active RVT pages',lambda:suite.session.call('get_rvt_status'),
        lambda r:r['effective'] and r['readyPages']>0 and r['requiredPages']>0,90)
    return {'vsm':vsm,'rvt':rvt}


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server",type=Path,default=ROOT/"build/ninja-engine-test-release/mcp_app")
    parser.add_argument("--runtime-dir",type=Path,default=record_path("records/logs/render-lab/runtime"))
    parser.add_argument("--pid",required=True,type=int,help="PID of this project's owned editor")
    parser.add_argument("--seconds",type=int,default=6)
    parser.add_argument("--only",help="Comma-separated performance case IDs")
    parser.add_argument("--unprofiled",action="store_true",help="Also sample gameplay frame intervals without a collector")
    parser.add_argument('--require-resolution',type=int,nargs=2)
    parser.add_argument("--on-only",action="store_true")
    parser.add_argument("--cases-file",type=Path,default=PROJECT/"tests/performance_cases.json")
    args=parser.parse_args()
    require(args.seconds>=3,"Use at least three seconds per sample")
    label=datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ")+"-"+uuid.uuid4().hex[:6]
    output=record_path("records/performance/raw/render-lab")/label
    output.mkdir(parents=True,exist_ok=False)
    archive=record_path("records/performance/reports/render-lab")/label
    archive.mkdir(parents=True,exist_ok=False)
    tools={"capture":ROOT/"build/performance-tools/capture/capture/tracy-capture",
           "csvexport":ROOT/"build/performance-tools/analyze/csvexport/tracy-csvexport",
           "frameexport":ROOT/"build/performance-tools/analyze/tracy-frameexport"}
    require(all(p.is_file() for p in tools.values()),"Build the existing performance tools first")
    cache=(ROOT/"build/local-ninja-release/CMakeCache.txt").read_text()
    require("ENGINE_ENABLE_TRACY:BOOL=ON" in cache,"Export the Release editor with Tracy enabled first")
    executable=ROOT/"output/macos/arm64/release/editor/editor_app"
    command=subprocess.check_output(["ps","-p",str(args.pid),"-o","command="]).decode()
    require(str(executable) in command and str(PROJECT) in command,"PID does not identify this project's exported editor")
    source_roots=["src","include/engine","cmake","scripts/performance","scripts/record_storage.py",
                  "scripts/editor_mcp_session.py","docs","projects/showcase/assets/shaders","tests",
                  "third_party/overlay-ports","vcpkg.json","CMakeLists.txt"]
    patch=subprocess.check_output(["git","diff","--binary","HEAD","--",*source_roots],cwd=ROOT)
    untracked=subprocess.check_output(["git","ls-files","--others","--exclude-standard","-z",
                                       "--",*source_roots],cwd=ROOT).split(b'\0')
    for entry in untracked:
        if not entry:
            continue
        child=subprocess.run(["git","diff","--no-index","--binary","--","/dev/null",
                              entry.decode()],cwd=ROOT,stdout=subprocess.PIPE)
        require(child.returncode in [0,1],"Cannot preserve the untracked source snapshot")
        patch+=child.stdout
    (output/"source.patch").write_bytes(patch)
    for source, destination in [(ROOT/"docs", "engine"), (PROJECT/"docs", "project")]:
        if source.is_dir():
            shutil.copytree(source, output/"documents"/destination)
    for name in ["tests", "tools"]:
        shutil.copytree(PROJECT/name, output/"reproduction/render-lab"/name,
                        ignore=shutil.ignore_patterns("__pycache__"))
    base={"head":git("rev-parse","HEAD"),"branch":git("branch","--show-current"),
          "dirtyDiffSha256":hashlib.sha256(subprocess.check_output(["git","diff","HEAD"],cwd=ROOT)).hexdigest(),
          "binarySha256":digest(executable),"os":platform.platform(),"architecture":platform.machine(),
          "sourcePatchSha256":hashlib.sha256(patch).hexdigest(),
          "backend":"Metal","build":"Release, test support and Tracy enabled",
          "logicalWindow":[960,540],"samplingSeconds":args.seconds,"warmupFrames":90,
          "notes":["No screenshots, import, offline analysis or MCP polling inside the timed capture",
                   "RSS samples include editor, project, native allocator and mapped resources",
                   "Texture and render-target memory are estimates and overlap; do not sum them as RSS",
                   "GPU time is included only when reported by the graphics backend",
                   "One representative pair per optimization; timings are observations, not a performance guarantee"]}
    parallel=PROJECT/'settings/runtime-parallel.toml'
    base['runtimeParallelSha256']=digest(parallel)
    base['shadowAtlasSize']=tomllib.loads(parallel.read_text())['common']['rendering']['shadow_atlas_size']
    manifest=json.loads(args.cases_file.read_text())
    selected=args.only.split(',') if args.only else manifest.get('defaultCases')
    if selected is not None:
        unknown=set(selected)-{c['id'] for c in manifest['cases']}
        require(not unknown,'Unknown performance case IDs: '+', '.join(sorted(unknown)))
    cases=[c for c in manifest["cases"] if selected is None or c["id"] in selected]
    require(cases,"No performance cases selected")
    result={"metadata":base,"cases":[],"rawDirectory":str(output),"status":"running"}
    pending=[]
    with EditorMcpSession(args.server,PROJECT,args.runtime_dir,archive/"receipts.jsonl",timeout=150) as session:
        suite=Suite(session,archive)
        original=suite.original_render
        window=suite.native()['window']
        base['logicalWindow']=[window['logicalWidth'],window['logicalHeight']]
        if args.require_resolution:
            require(original['size']==args.require_resolution,'Unexpected initial framebuffer size')
        try:
            initial_actions=[{"op":"timing","vsync":False,"fps":-1}]
            if not all(c.get('fullEffects') for c in cases):
                initial_actions.append({"op":"msaa","value":1})
            suite.native(actions=initial_actions)
            for case in cases:
                row={"case":case,"samples":[],"issues":[]}
                result["cases"].append(row)
                suite.scene(case["scene"])
                suite.native(camera=camera_pose(case["position"],case["target"],case.get("fov",60)))
                fixture=(PROJECT/'tests'/case['fixture']).read_text() if 'fixture' in case else None
                fixture_ready=False
                try:
                    if fixture:
                        setup={**case.get('fixtureArgs',{}),'operation':'setup'}
                        row['fixture']=execute(session,suite.run,fixture,setup,case['fixture'])
                        fixture_ready=True
                    suite.actions(case.get("prepare",[]))
                    modes=["baseline"]
                    if case.get('fullEffects'):
                        require('on' in case,'A full-effects case needs an enabled configuration')
                        modes=["on"]
                    elif "on" in case:
                        modes=["on"] if args.on_only else ["off","on"]
                    for mode in modes:
                        suite.actions(case.get(mode,[]))
                        suite.settle(90)
                        before=suite.snapshot()
                        if case.get('fullEffects'):
                            before['effectEvidence']=full_effects_evidence(suite,before,case.get('samples',4))
                        if args.require_resolution:
                            require(before['native']['render']['size']==args.require_resolution,
                                    'Unexpected framebuffer size before the measurement')
                        if case.get('motion'):
                            row['motion']=execute(session,suite.run,fixture,{'operation':'start_motion'},case['fixture'])
                        unprofiled=None
                        if args.unprofiled:
                            source=(PROJECT/"tests/frame_sampler.ts").read_text()
                            (archive/"frame-sampler.ts").write_text(source)
                            print(f"UNPROFILED {case['id']} {mode}",flush=True)
                            try:
                                connection=subprocess.run(["/usr/sbin/lsof","-nP","-a","-p",str(args.pid),
                                    "-iTCP:8086","-sTCP:ESTABLISHED"],stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True)
                                require(connection.returncode==1 and not connection.stdout and not connection.stderr,
                                        "A Tracy collector is connected or its connection state could not be checked")
                                execute(session,suite.run,source,{"operation":"start","seconds":args.seconds},"frame-sampler.ts")
                                # Leave time for the skipped frames and host scheduling before
                                # reading once, keeping MCP polling out of the timed window.
                                time.sleep(args.seconds+2)
                                unprofiled=execute(session,suite.run,source,{"operation":"status"},"frame-sampler.ts")
                                write_json(archive/(case['id']+'-'+mode+'-unprofiled.json'),unprofiled)
                                require(unprofiled['done'] and not unprofiled['error'],"Frame sampler did not complete")
                                frames=unprofiled['frames']
                                require(frames and abs(unprofiled['lastWallMs']-unprofiled['firstWallMs']-sum(frames))<=min(max(frames),100)+5,
                                        "Gameplay delta time does not match the full wall-clock interval")
                                from statistics import mean
                                def percentile(p):
                                    values=sorted(frames);index=(len(values)-1)*p
                                    lo=int(index);hi=min(len(values)-1,lo+1)
                                    return values[lo]+(values[hi]-values[lo])*(index-lo)
                                unprofiled['summary']={"count":len(frames),"mean":mean(frames),
                                    "p50":percentile(.5),"p95":percentile(.95),"p99":percentile(.99),"max":max(frames)}
                                write_json(archive/(case['id']+'-'+mode+'-unprofiled.json'),unprofiled)
                            finally:
                                execute(session,suite.run,source,{"operation":"cancel"},"frame-sampler.ts")
                            suite.settle(90)
                        metadata={**base,"case":case["id"],"mode":mode,"camera":case,
                                  "actualSettings":before,"pid":args.pid}
                        if unprofiled:metadata['unprofiledFrameMs']=unprofiled['summary']
                        path=output/(case["id"]+"-"+mode)
                        metadata_path=path.with_suffix(".metadata.json")
                        write_json(metadata_path,metadata)
                        native_path=path.with_suffix('.metal.trace')
                        native_process=None
                        if case.get('nativeTrace'):
                            # Instruments finalizes a live document. Stage that work on APFS
                            # and archive the closed document to the selected records volume.
                            native_stage = Path(tempfile.mkdtemp(prefix='engine-metal-', dir='/private/tmp'))
                            native_recording = native_stage / native_path.name
                            native_env = {**os.environ, 'TMPDIR': str(native_stage)}
                            native_log=archive/(case['id']+'-'+mode+'-metal.log')
                            with native_log.open('w') as log:
                                native_process=subprocess.Popen(
                                    ['xcrun','xctrace','record','--template','Metal System Trace',
                                     '--attach',str(args.pid),'--time-limit',f'{args.seconds+4}s',
                                     '--no-prompt','--output',str(native_recording)],
                                    stdout=log,stderr=subprocess.STDOUT,env=native_env)
                            deadline=time.monotonic()+8
                            while native_process.poll() is None and time.monotonic()<deadline:
                                if 'Starting recording' in native_log.read_text(errors='replace'):
                                    break
                                time.sleep(0.10)
                        print(f"CAPTURE {case['id']} {mode}",flush=True)
                        start=time.monotonic()
                        child=subprocess.run([sys.executable,str(ROOT/"scripts/performance/capture.py"),
                            "--capture",str(tools["capture"]),"--output",str(path),
                            "--metadata",str(metadata_path),"--pid",str(args.pid),"--seconds",str(args.seconds)],
                            stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True)
                        (archive/(case["id"]+"-"+mode+".log")).write_text(child.stdout)
                        sample={"mode":mode,"before":before,"directory":str(path),
                                "elapsedSeconds":time.monotonic()-start,"captureExitCode":child.returncode}
                        if native_process:
                            try:
                                sample['nativeTraceExitCode']=native_process.wait(timeout=60)
                            except subprocess.TimeoutExpired:
                                native_process.terminate()
                                native_process.wait(timeout=5)
                                sample['nativeTraceExitCode']=124
                            if native_recording.is_dir():
                                try:
                                    shutil.copytree(native_recording, native_path)
                                except OSError as error:
                                    raise RuntimeError(f'Cannot archive Metal recording; retained at {native_recording}') from error
                                sample['nativeTrace']=str(native_path)
                            shutil.rmtree(native_stage)
                        if case.get('motion'):
                            execute(session,suite.run,fixture,{'operation':'stop_motion'},case['fixture'])
                            suite.settle(12)
                        after=suite.snapshot()
                        if case.get('fullEffects'):
                            after['effectEvidence']=full_effects_evidence(suite,after,case.get('samples',4))
                            require(before['settings']==after['settings'] and
                                    before['native']['render']==after['native']['render'],
                                    'Full-effects render settings changed during sampling')
                        if args.require_resolution:
                            require(after['native']['render']['size']==args.require_resolution,
                                    'Unexpected framebuffer size after the measurement')
                        sample['after']=after
                        if unprofiled:sample['unprofiledFrameMs']=unprofiled['summary']
                        row["samples"].append(sample)
                        if child.returncode:
                            row["issues"].append(f"Capture failed for {mode}; inspect the preserved capture log")
                            row["status"]="failed"
                            result["status"]="failed"
                            write_json(archive/"result.json",result)
                            raise RuntimeError("Performance capture failed; repair it before continuing")
                        pending.append((row,sample,path))
                        if case.get('fullEffects'):
                            folder=archive/(case['id']+'-'+mode)
                            folder.mkdir()
                            sample['screenshot']=suite.capture(folder,'frame')
                        if native_process and (sample['nativeTraceExitCode'] or not sample.get('nativeTrace')):
                            row["issues"].append(f"Metal recording failed for {mode}; inspect the native log")
                            row["status"]="failed"
                            result["status"]="failed"
                            write_json(archive/"result.json",result)
                            raise RuntimeError("Metal recording did not close successfully")
                        write_json(archive/"result.json",result)
                finally:
                    suite.actions(case.get("cleanup",case.get("off",[])))
                    if fixture_ready:
                        execute(session,suite.run,fixture,{'operation':'cleanup'},case['fixture'])
                    suite.restore_settings(case["scene"])
        finally:
            suite.native(actions=[{"op":"timing","vsync":original["vsync"],"fps":original["targetFps"]},
                                  {"op":"msaa","value":original["msaa"]},
                                  {"op":"anisotropy","value":original["anisotropy"]}])
            suite.hud_visible(True)
    # Analyze after all timed samples; exporters must not compete with the renderer.
    for row,sample,path in pending:
        analysis=path/"analysis"
        print(f"ANALYZE {row['case']['id']} {sample['mode']}",flush=True)
        metal_args=[]
        if sample.get('nativeTrace'):
            tables=path/'metal-tables'
            tables.mkdir()
            for schema in ('metal-application-encoders-list','metal-gpu-intervals'):
                subprocess.run(['xcrun','xctrace','export','--input',sample['nativeTrace'],
                     '--xpath',f'/trace-toc/run[@number="1"]/data/table[@schema="{schema}"]',
                     '--output',str(tables/(schema+'.xml'))],check=True,timeout=45)
            metal_args=['--metal-tables',str(tables)]
        child=subprocess.run([sys.executable,str(ROOT/"scripts/performance/summarize_trace.py"),
            "--trace",str(path/"capture.tracy"),"--csvexport",str(tools["csvexport"]),
            "--frameexport",str(tools["frameexport"]),"--output-dir",str(analysis),*metal_args],
            stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True)
        (archive/(row["case"]["id"]+"-"+sample["mode"]+"-analysis.log")).write_text(child.stdout)
        if child.returncode:
            row["issues"].append(f"Analysis failed for {sample['mode']}; preserve the raw trace")
            row["status"]="failed"
            result["status"]="failed"
            write_json(archive/"result.json",result)
            raise RuntimeError("Performance analysis failed; repair it and reuse the preserved raw trace")
        summary=json.loads((analysis/"summary.json").read_text())
        capture=json.loads((path/"capture.json").read_text())
        sample.update(frameMs=summary["frame_ms"],fps=summary["frame_fps"],
            plots={k:v for k,v in summary["plots"].items() if k.startswith(("Bgfx.","Render.","Meshlet.","ResourceGraph.","Vsm.","Rvt."))},
            rssBytes=capture.get("rss_summary_bytes"),traceSha256=capture["trace_sha256"])
        required={"Host.frame","Host.pollEvents","Host.systemsTick","Render.prepareSceneResources",
                  "Render.prepareProgress","Render.drawScene","Render.opaqueSubmit","Render.depthSubmit",
                  "Render.bgfxFrame","Render.profileStats","Render.profileMemory","ResourceGraph.tick"}
        missing=required-set(summary["coverage"]["observed_zone_names"])
        require(not missing,"Detailed trace is missing required stages: "+', '.join(sorted(missing)))
        require(summary["coverage"]["bgfx_callback_events"]>0,"Trace has no bgfx internal callbacks")
        require(bool(summary["renderer_views"]["views"]),"Trace has no native per-view timing records")
        if row['case'].get('fullEffects'):
            metal_views=summary.get('metal_encoders',{}).get('views',[])
            active={v['view_id'] for v in metal_views}
            ssr_hierarchy=any(v['name']=='SSR depth hierarchy' for v in metal_views)
            if row['case'].get('nativeTrace'):
                require({33,113,126,127} <= active,'Major views are missing from the labelled Metal trace')
                if row['case'].get('motion'):
                    require(112 in active and ssr_hierarchy,
                            'Moving view did not update AO and the SSR depth hierarchy')
            if row['case'].get('motion'):
                timed={v['view_id'] for v in summary['renderer_views']['views'] if v['gpu_available']}
                main_point=set(range(84,90)) <= timed
                reflected_point=any(set(range(first,first+6)) <= timed for first in (7,46))
                shared=summary['plots'].get('Render.shadowSharedLocalPages',{}).get('max',0)>=6
                cached_point=summary['plots'].get('Render.shadowReusedLocalPages',{}).get('p50',0)>=6
                require(213 in timed and (main_point or (reflected_point and shared) or cached_point),
                        'Moving view lacks a VSM update or complete point-light faces')
            else:
                ao_reuse=summary['plots'].get('Render.aoDepthReused',{}).get('mean',0)
                ssr_reuse=summary['plots'].get('Render.ssrDepthReused',{}).get('mean',0)
                require((112 in active or ao_reuse>.99) and (ssr_hierarchy or ssr_reuse>.99),
                        'Steady view did not compute or reuse AO and the SSR depth hierarchy')
                require(summary['plots'].get('Vsm.feedbackReused',{}).get('mean',0)>.99 and
                        summary['plots'].get('Render.shadowCacheHit',{}).get('mean',0)>.99,
                        'Steady view did not reuse VSM feedback and both shadow regions')
        sample["analysis"]=str(analysis/"summary.json")
        sample["report"]=str(analysis/"report.html")
        sample["coverage"]=summary["coverage"]
        require(sample["plots"].get("Bgfx.drawCalls",{}).get("count",0)>0,"Trace has no native draw-call samples")
        sample["gpuTimeAvailable"]="Bgfx.gpuFrameMs" in sample["plots"]
        write_json(archive/"result.json",result)
    report=archive/"performance-report.html"
    command=[sys.executable,str(ROOT/"scripts/performance/trace_report.py")]
    for _,sample,_ in pending:
        command.extend(["--analysis",sample["analysis"]])
    command.extend(["--output",str(report)])
    child=subprocess.run(command,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True)
    (archive/"report.log").write_text(child.stdout)
    if child.returncode:
        result["status"]="failed"
        result["reportError"]="Localized performance report generation failed"
        write_json(archive/"result.json",result)
        raise RuntimeError("Performance report failed; preserve the summaries and repair it")
    if args.unprofiled:
        from performance.trace_report import table,escape
        locale=json.loads((PROJECT/"tests/performance_report.zh-cn.json").read_text())
        rows=[]
        for case in result['cases']:
            for sample in case['samples']:
                values=sample['unprofiledFrameMs']
                rows.append([escape(case['case']['id']),escape(locale['modes'].get(sample['mode'],sample['mode'])),
                    str(values['count']),*[f"{values[key]:.3f}" for key in ['p50','p95','mean','max']]])
        section='<h2>'+escape(locale['title'])+'</h2><p>'+escape(locale['note'])+'</p>'+table(locale['headers'],rows)
        report.write_text(report.read_text().replace('</p>','</p>'+section,1))
    result["report"]=str(report)
    for row in result["cases"]:
        row["status"]="failed" if row["issues"] else "captured"
    result["status"]="captured" if all(c["status"]=="captured" for c in result["cases"]) else "failed"
    result["ended"]=datetime.now(timezone.utc).isoformat()
    write_json(archive/"result.json",result)
    (record_path("records/logs/render-lab/session-files/latest-render-performance.txt")).write_text(str(archive)+"\n")
    print(f"Performance archive: {archive}",flush=True)
    print(f"Performance report: {report}",flush=True)
    return 0 if result["status"]=="captured" else 1


if __name__=="__main__":
    raise SystemExit(main())
