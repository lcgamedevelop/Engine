"""Verify measured-frame accounting, delayed GPU records and localized reports."""
import json
import os
import subprocess
from pathlib import Path
import sys
import tempfile
import unittest
from xml.etree import ElementTree

ROOT=Path(__file__).resolve().parents[3]
sys.path.insert(0,str(ROOT/'scripts/performance'))
from analysis_views import frame_breakdown, native_view_timings
from analysis_metal import metal_encoder_timings
from summarize_trace import statistics_of
from trace_report import write_reports


def event(name,first,stop,thread='main'):
    return {'name':name,'src_file':'unit.cpp','src_line':'1','thread':thread,
            'ns_since_start':str(first),'exec_time_ns':str(stop-first)}


def view(kind,identity,first,stop,frame=10,name='Opaque',timestamp=1):
    data={'viewId':identity,'name':name,'group':4,'sourceFrame':frame,
          'begin':first,'end':stop,'frequency':1000}
    return {'total_ns':str(timestamp),'MessageName':'Render.'+kind+' '+json.dumps(data)}


class AnalysisTest(unittest.TestCase):
    def test_native_metal_joins_active_intervals_and_merges_overlaps(self):
        def write_table(directory, name, columns, rows):
            document=ElementTree.Element('trace-query-result')
            node=ElementTree.SubElement(document,'node')
            schema=ElementTree.SubElement(node,'schema',name=name)
            for column in columns:
                ElementTree.SubElement(ElementTree.SubElement(schema,'col'),'name').text=column
            for values in rows:
                row=ElementTree.SubElement(node,'row')
                for value in values:
                    element=ElementTree.SubElement(row,'value')
                    if isinstance(value,dict):
                        element.attrib.update(value)
                    else:
                        element.text=value
            ElementTree.ElementTree(document).write(directory/f'{name}.xml')

        with tempfile.TemporaryDirectory() as temporary:
            directory=Path(temporary)
            write_table(directory,'metal-application-encoders-list',
                        ['Frame','Encoder','Event Type','Encoder Id'],
                        [['1',' 112C  ASSAO Q2','Encoding','123']])
            write_table(directory,'metal-gpu-intervals',
                        ['Creation','Duration','Channel Name','State','Encoder Id'],
                        [['1000000','2000000','Compute','Active','123'],
                         ['2000000','2000000','Compute','Active','123'],
                         ['5000000','7000000','Compute','Waiting','123'],
                         ['1000000','8000000','Compute','Active','999']])
            result=metal_encoder_timings(directory,statistics_of)
        self.assertEqual(result['frames'],1)
        self.assertEqual(result['views'][0]['view_id'],112)
        self.assertEqual(result['views'][0]['execution_ms']['p50'],3)
        self.assertEqual(result['passes'][0]['name'],'ASSAO Q2')

    def test_nested_frames_and_parallel_threads_do_not_double_count(self):
        events=[]
        own=[]
        for origin in [0,10_000_000]:
            for name,a,b,self_ns in [('Host.frame',0,10,0),('Stage',0,6,4),
                                     ('Leaf',1,3,2),('Wait',6,10,4)]:
                row=event(name,origin+a*1_000_000,origin+b*1_000_000)
                events.append(row)
                own.append({**row,'exec_time_ns':str(self_ns*1_000_000)})
        worker=event('Worker',5_000_000,15_000_000,'worker')
        events.append(worker);own.append(worker)
        result=frame_breakdown(events,own,'Host.frame',20_000_000)
        self.assertEqual(result['frames'],2)
        self.assertEqual(result['direct_stage_coverage_percent'],100)
        root=result['roots'][0]
        self.assertEqual(root['per_frame_ms'],10)
        stage=next(row for row in root['children'] if row['name']=='Stage')
        self.assertEqual(stage['per_frame_ms'],6)
        self.assertEqual(stage['self_per_frame_ms'],4)
        self.assertEqual(stage['calls'],2)
        self.assertEqual(sum(row['per_frame_ms'] for row in root['children']),10)
        self.assertEqual(next(row for row in result['threads'] if row['thread']=='worker')['covered_window_percent'],50)
        self.assertEqual(next(row for row in result['threads'] if row['thread']=='main')['wait_related_ms'],8)

    def test_crossed_cpu_scopes_are_rejected(self):
        events=[event('Host.frame',0,20),event('A',1,10),event('B',9,15)]
        with self.assertRaises(ValueError):
            frame_breakdown(events,events,'Host.frame',20)

    def test_missing_self_time_is_not_replaced_by_inclusive_time(self):
        events=[event('Host.frame',0,20),event('Stage',1,10)]
        with self.assertRaises(ValueError):
            frame_breakdown(events,events[:1],'Host.frame',20)

    def test_delayed_gpu_frames_are_retained_and_duplicate_polls_are_removed(self):
        first=view('gpuView',80,100,110)
        messages=[first,first,view('gpuView',113,105,115),
                  view('gpuView',80,50,55,frame=9),view('cpuView',130,1,4,frame=-1)]
        result=native_view_timings(messages,0,20,statistics_of)
        self.assertEqual(result['raw_unique_records']['gpuView'],3)
        shadow=next(row for row in result['views'] if row['view_id']==80)
        self.assertEqual(shadow['gpu_source_frames'],[9,10])
        self.assertEqual(shadow['gpu_ms']['mean'],7.5)
        combined=next(row for row in result['gpu_view_frames'] if row['source_frame']==10)
        self.assertEqual(combined['union_ms'],15)
        self.assertEqual(combined['sum_ms'],20)
        self.assertEqual(combined['overlap_ms'],5)
        self.assertEqual(result['gpu_view_union_ms']['max'],15)
        self.assertEqual(result['gpu_group_spans'][0],
                         {'group':4,'gpu_ms':statistics_of([5,15])})
        self.assertEqual(result['missing_gpu_view_ids'],[130])
        self.assertEqual(next(row for row in result['views'] if row['view_id']==130)['gpu_ms'],{'count':0})

    def test_invalid_timestamps_and_unbalanced_callbacks_are_rejected(self):
        with self.assertRaises(ValueError):
            native_view_timings([view('gpuView',113,10,2)],0,20,statistics_of)
        with self.assertRaises(ValueError):
            native_view_timings([{'total_ns':'1','MessageName':'Bgfx.profilerStackImbalance'}],0,20,statistics_of)

    def test_view_share_uses_only_matching_gpu_frames_and_unions_overlaps(self):
        rows=[view('gpuFrame',65535,90,130),view('gpuView',80,100,110),
              view('gpuView',80,105,115),view('gpuView',113,120,140),
              view('gpuView',80,50,55,frame=9),view('gpuFrame',65535,50,100,frame=8),
              view('gpuFrame',65535,60,100,frame=8),view('gpuView',80,70,75,frame=8)]
        result=native_view_timings(rows,0,20,statistics_of)
        shares={v['view_id']:v['gpu_frame_share_percent'] for v in result['views']}
        self.assertEqual(shares[80],statistics_of([37.5]))
        self.assertEqual(shares[113],{'count':0})

    def test_workload_discovers_new_counters_and_matches_the_source_frame(self):
        def work(frame,counts):
            data={'viewId':5,'sourceFrame':frame,'counts':counts}
            return {'total_ns':'1','MessageName':'Render.viewWorkload '+json.dumps(data)}
        row=work(7,{'newCounter':0,'submitted':4})
        messages=[row,row,work(9,{'newCounter':12}),view('gpuView',5,12,22,frame=7),
                  view('gpuView',6,12,22,frame=9)]
        metrics=native_view_timings(messages,0,20,statistics_of)['workload_metrics']
        self.assertEqual(metrics[0],{'view_id':5,'name':'newCounter',
            'counts':statistics_of([0,12]),'gpu_matched_frames':1})
        self.assertEqual(metrics[1]['counts'],statistics_of([4]))
        with self.assertRaises(ValueError):
            native_view_timings([row,work(7,{'newCounter':1})],0,20,statistics_of)

    @unittest.skipUnless(sys.platform in ('darwin','linux'), 'The capture wrapper requires a PTY')
    def test_capture_preserves_raw_trace_when_optional_export_fails(self):
        with tempfile.TemporaryDirectory() as directory:
            root=Path(directory).resolve()
            (root/'.engine-records-root').touch()
            metadata=root/'input.json'
            metadata.write_text('{}')
            capture=root/'capture'
            capture.write_text("#!"+sys.executable+"\nimport pathlib,sys\n"
                               "print('Timer resolution:',flush=True)\n"
                               "pathlib.Path(sys.argv[-1]).write_bytes(b'trace')\n")
            capture.chmod(0o700)
            args=[sys.executable,ROOT/'scripts/performance/capture.py','--capture',capture,
                  '--metadata',metadata,'--seconds','1']
            env={**os.environ,'ENGINE_RECORDS_ROOT':str(root),'ENGINE_RECORDS_FALLBACK_ROOT':str(root)}
            for name,tools,expected in [('raw',[],0),('failed',['--csvexport',root/'missing',
                                                                '--frameexport',root/'missing'],1)]:
                output=root/name
                run=subprocess.run([*args,'--output',output,*tools],env=env,capture_output=True)
                self.assertEqual(run.returncode,expected,(run.stdout,run.stderr))
                receipt=json.loads((output/'capture.json').read_text())
                self.assertTrue(receipt['success'])
                self.assertEqual((output/'capture.tracy').read_bytes(),b'trace')
                if tools:
                    self.assertEqual(receipt['analysis']['status'],'failed')
                    self.assertIn('Analysis failed',(output/'analysis.log').read_text())
                    self.assertFalse((output/'report.html').exists())
                else:
                    self.assertNotIn('analysis',receipt)

    def test_report_includes_custom_markers_beyond_hotspots_and_custom_plots(self):
        locale=json.loads((ROOT/'scripts/performance/locales/zh-cn.json').read_text())
        zones=[{'name':f'Stage{i}','source':'unit.cpp','line':i,'thread':'main',
                'self_ms':statistics_of([10])} for i in range(50)]
        zones.append({'name':'Custom<&>','source':'unit.cpp','line':100,'thread':'worker',
                      'self_ms':statistics_of([1,3])})
        sample={'trace':'a.tracy','trace_sha256':'0'*64,'window':{'seconds':1},
                'frame_ms':statistics_of([10]),'zones':zones,
                'renderer_views':{'workload_metrics':[{'view_id':5,'name':'New<counter>',
                                  'counts':statistics_of([0,12]),'gpu_matched_frames':1}]},
                'plots':{'Project<&>Bytes':statistics_of([1048576,2097152])}}
        with tempfile.TemporaryDirectory() as directory:
            path=Path(directory)
            source=path/'summary.json'
            source.write_text(json.dumps(sample))
            document=write_reports([source],path/'report.html').read_text()
        self.assertNotIn('Custom<&>',document)
        self.assertNotIn('Project<&>Bytes',document)
        self.assertIn('New&lt;counter&gt;',document)
        self.assertNotIn('New<counter>',document)
        for section,name,expected in [
            ('remaining_zones','Custom&lt;&amp;&gt;', ['2','2.000','2.900']),
            ('sampled_plots','Project&lt;&amp;&gt;Bytes', ['2','1572864','2044723.2'])]:
            details=document.split('<summary>'+locale[section],1)[1].split('</details>',1)[0]
            self.assertIn(name,details)
            row=details.split(name,1)[1].split('</tr>',1)[0]
            for cell in expected:
                self.assertIn('>'+cell+'</td>',row)

    def test_report_is_localized_self_contained_and_escapes_trace_names(self):
        locale=json.loads((ROOT/'scripts/performance/locales/zh-cn.json').read_text())
        sample={'trace':'capture.tracy','trace_sha256':'0'*64,'window':{'seconds':1},
            'frame_ms':statistics_of([10,12]),'excluded_zone_events':0,'plots':{},
            'zones':[{'name':'<script>bad()</script>','source':'unit.cpp','line':1,
                'thread':'main','self_ms':statistics_of([1])}],
            'coverage':{'bgfx_callback_events':0},'cpu_frames':{'frames':2,'roots':[],'threads':[]},
            'frame_intervals':[{'duration_ms':10},{'duration_ms':12}],
            'renderer_views':{'views':[],'missing_gpu_view_ids':[]}}
        with tempfile.TemporaryDirectory() as directory:
            sources=[]
            for mode in ['off','on']:
                target=Path(directory)/mode
                (target/'analysis').mkdir(parents=True)
                source=target/'analysis/summary.json'
                source.write_text(json.dumps(sample))
                (target/'capture.json').write_text(json.dumps({
                    'metadata':{'case':'test-case','mode':mode,'backend':'Metal',
                        'actualSettings':{'native':{'render':{'vsync':False}}}},
                    'rss_summary_bytes':{'max':1048576}}))
                sources.append(source)
            report=write_reports(sources,Path(directory)/'report.html').read_text()
            labeled=write_reports(sources,Path(directory)/'labeled.html',
                                  ['Before <unsafe>','After']).read_text()
            self.assertIn('Before &lt;unsafe&gt;',labeled)
            self.assertNotIn('<unsafe>',labeled)
            with self.assertRaises(ValueError):
                write_reports(sources,Path(directory)/'invalid.html',['Only one'])
        self.assertIn('lang="zh-CN"',report)
        self.assertIn(locale['title'],report)
        self.assertIn(locale['unknown'],report)
        self.assertIn(locale['modes']['off'],report)
        self.assertIn(locale['modes']['on'],report)
        self.assertIn(locale['conditions'],report)
        self.assertIn(locale['paired_observations'],report)
        self.assertIn('&lt;script&gt;bad()',report)
        self.assertNotIn('<script>bad()',report)
        self.assertNotIn('<script src=',report)
        self.assertIn('viewBox="0 0 1000 190"',report)


if __name__=='__main__':
    unittest.main()
