# Android 真机性能分析工具

已有系统记录可直接用 Perfetto 打开；已有引擎记录可用仓库工具离线生成报告。需要补采时，按缺少的证据选择工具。Vulkan 渲染耗时、线程等待与实际呈现可以在一次运行中观测。[Perfetto 查看器](https://ui.perfetto.dev/) · [引擎采集与报告工具](performance.md#工具使用)

| 要回答的问题 | 工具与读数 |
| --- | --- |
| 哪个引擎通道慢，提交了多少工作？ | Tracy 的 `Render.gpuView` 和 `Render.viewWorkload` 按 `viewId`、`sourceFrame` 配对。 |
| 慢帧时 CPU 在运行、等待调度，还是等待 GPU？ | Perfetto 的线程调度、唤醒、GPU 完成信号及 on-CPU 调用栈。要深入原生 CPU 函数，可用 NDK 自带的 [Simpleperf](https://developer.android.com/ndk/guides/simpleperf)。 |
| GPU 正在绘制、搬运还是等待？ | Android Performance Analyzer（APA）的 System Profiler 或设备上的 Perfetto，结合 GPU 阶段和厂商计数器。Arm Streamline 的 GPU 硬件计数面向 Mali / Immortalis，Adreno 需读取高通驱动提供的指标。[APA 下载](https://developer.android.com/android-performance-analyzer) · [Arm Streamline](https://developer.arm.com/Tools%20and%20Software/Streamline%20Performance%20Analyzer) |
| 实际绑定了哪个渲染目标、着色器或纹理？ | 系统时间线无法分辨具体绑定时，用帧调试器检查目标帧的管线状态和附件读者。[AGI 单帧检查](https://developer.android.com/agi/frame-trace/frame-profiler) |

## 分析包与设备能力

沿项目的正式资源插件打包，保留 Release 优化、运行资源和画质。需要引擎标记时，在 Android Release 预设启用 `-DENGINE_ENABLE_TRACY=ON`，构建并安装分析 APK。项目打包命令从仓库根目录运行，`PROJECT_DIR` 为选定的项目，`ASSET_BUILDER` 为宿主 Release 的 `asset_build_app`。

```sh
cmake --preset android-arm64-release -DENGINE_ENABLE_TRACY=ON
python3 scripts/build_android.py --config release --project "$PROJECT_DIR" --asset-builder "$ASSET_BUILDER"
```

Tracy 开关同时添加采集连接需要的 `android.permission.INTERNET`。原生符号保留在主机，核对未剥离的 `libmain.so` 与 APK 内 ELF 的 GNU Build ID。系统调度可用普通 ADB 权限录制；零售设备的应用调用栈需系统允许 shell 分析该应用。对于需要 Vulkan 层数据的分析包，Google 建议在清单启用 `android:debuggable`，同时保留原生 Release 优化。Tracy 编译开关本身不会设置这个属性。仅在专用分析构建的 Gradle `buildTypes.release` 中设置 `debuggable = true`，可保留优化过的原生库；发行包使用原 release 设置。用 SDK 的 `apkanalyzer manifest debuggable "$PROFILE_APK"` 核对分析包实际清单。[Android 应用打包](../building.md) · [APA 设备和应用要求](https://developer.android.com/android-performance-analyzer/quickstart) · [Perfetto CPU 调用栈](https://perfetto.dev/docs/getting-started/cpu-profiling)

**使用 APA 图形界面。** 在主机安装 APA 和 Android SDK Platform-Tools。连接并授权实体设备，在 APA 项目中打开 **Record Trace**，选择设备。测稳态场景用 **Record a running app** 和手动开始。**GPU counters → Configure** 会列出此驱动可选的计数，勾选能区分待查原因的项。打开 **Use custom trace configuration** 可查看及复用当前选择生成的 Perfetto 配置。硬件计数、Vulkan 图层及设备验证状态以实际设备为准。[APA 录制设置](https://developer.android.com/android-performance-analyzer/run)

**使用 ADB 和 Perfetto。** 以下主机命令从已导出的 `ANDROID_SERIAL` 选取设备。`RUN_DIR` 为 `ENGINE_RECORDS_ROOT` 下本轮新建的绝对目录。从仓库根目录执行。应用启动后查询服务和提供者，保留驱动给出的计数名称、ID、单位、采样周期和可同时选择的组。

```sh
adb devices -l
adb -s "$ANDROID_SERIAL" shell perfetto --query
adb -s "$ANDROID_SERIAL" exec-out perfetto --query-raw > "$RUN_DIR/service.pb"
```

保存的 `service.pb` 是 Perfetto 的 `perfetto.protos.TracingServiceState`。需要命令行读取 ID 和单位时，在对应的 Perfetto 源码根用 `protoc -I . --decode=perfetto.protos.TracingServiceState protos/perfetto/common/tracing_service_state.proto < "$RUN_DIR/service.pb"` 查看 `gpu_counter_descriptor`。

在支持的 Adreno 设备上，`gpu.counters` 可能在驱动采集服务启动后才注册。优先让 APA 管理采集服务。纯命令行可从 [AGI 官方发行包](https://github.com/google/agi/releases)中与设备 ABI 对应的辅助 APK 提取 `assets/agi_launch_producer`。该程序加载设备厂商的 `libgpudataproducer.so`。启动器会读取既有 PID 文件并尝试结束其指向的进程，因此只有在数据源未注册、确认没有其他采集会话且 PID 文件不存在时，才手动启动。以下命令在专用终端执行，`AGI_HELPER_APK` 指向该辅助 APK。[Google AGI 启动器](https://github.com/google/agi/blob/main/cmd/launch_producer/main.cpp) · [AGI 设备端装配](https://github.com/google/agi/blob/main/gapidapk/gapidapk.go)

```sh
(
  set -e
  adb -s "$ANDROID_SERIAL" shell test ! -e /data/local/tmp/agi_launch_producer.pid
  adb -s "$ANDROID_SERIAL" shell test ! -e /data/local/tmp/engine-agi-producer
  unzip -p "$AGI_HELPER_APK" assets/agi_launch_producer > "$RUN_DIR/agi_launch_producer"
  adb -s "$ANDROID_SERIAL" push "$RUN_DIR/agi_launch_producer" /data/local/tmp/engine-agi-producer
  adb -s "$ANDROID_SERIAL" shell chmod 755 /data/local/tmp/engine-agi-producer
  adb -s "$ANDROID_SERIAL" shell /data/local/tmp/engine-agi-producer
)
```

`gpu.renderstages` 可能由目标进程内的厂商层注册，和计数器服务分别检查。设备支持 `graphics.gpu.profiler.support` 且驱动需要启用该层时，先保存 `adb shell getprop debug.graphics.gpu.profiler.perfetto` 的原值，再通过 `adb shell setprop debug.graphics.gpu.profiler.perfetto 1` 设置。重启目标分析应用后再查 `perfetto --query`，确认阶段来自目标进程。此处的 `adb` 同样使用已设置的 `ANDROID_SERIAL`。缺少阶段或计数时，记录该项不可观测；设备空闲时的一次查询不能代表运行时能力。[AGI 设备属性设置](https://github.com/google/agi/blob/main/core/os/android/adb/commands.go)

## 同窗录制

下面是 Android 12+ 的配置示例。两个包名替换为实际应用 ID。示例计数 ID 对应一版 Adreno 710 驱动的总线忙、纹理读取停顿、L2 等待系统内存、片元着色时间、外存读和写。使用前按当前设备描述符替换，或直接采用 APA 为该设备生成的 `gpu_counter_config`。文件保存在 `$RUN_DIR/config.pbtxt`。5 ms 是请求的计数周期，99 Hz 是 CPU 栈采样频率。

```textproto
buffers { size_kb: 65536 fill_policy: RING_BUFFER }
duration_ms: 22000
write_into_file: true
file_write_period_ms: 500
flush_period_ms: 1000
data_sources { config { name: "android.surfaceflinger.frametimeline" } }
data_sources { config { name: "linux.process_stats" process_stats_config {
  scan_all_processes_on_start: true
} } }
data_sources { config { name: "linux.ftrace" ftrace_config {
  ftrace_events: "sched/sched_switch" ftrace_events: "sched/sched_waking"
  ftrace_events: "dma_fence/dma_fence_signaled"
  atrace_categories: "gfx" atrace_categories: "view" atrace_apps: "com.example.game"
} } }
data_sources { config { name: "linux.perf" perf_event_config {
  timebase { counter: SW_CPU_CLOCK frequency: 99 timestamp_clock: PERF_CLOCK_MONOTONIC }
  callstack_sampling { scope { target_cmdline: "com.example.game" } }
} } }
data_sources { config { name: "gpu.renderstages" } }
data_sources { config { name: "gpu.counters" gpu_counter_config {
  counter_period_ns: 5000000
  counter_ids: 104 counter_ids: 107 counter_ids: 111
  counter_ids: 37 counter_ids: 142 counter_ids: 143
} } }
```

目标场景就绪后录制。与系统记录同时需要 Tracy 时，先准备 `$RUN_DIR/metadata.json`（设备、应用与资源版本、镜头和画质），将 `TRACY_CAPTURE` 指向与引擎客户端匹配的主机采集程序。以下命令在同一主机终端依次执行，使用同一次应用运行；纯系统记录省略中间的 Tracy 命令。若使用 APA 录制，让 APA 负责系统记录，只需在其时间窗内启动 Tracy。

```sh
remote_trace="/data/misc/perfetto-traces/engine-$(date +%s)-$$.pftrace"
adb -s "$ANDROID_SERIAL" shell perfetto --txt -c - -o "$remote_trace" \
  < "$RUN_DIR/config.pbtxt" > "$RUN_DIR/perfetto.log" 2>&1 &
recorder_pid=$!
```

```sh
tracy_port=$(adb -s "$ANDROID_SERIAL" forward tcp:0 tcp:8086)
python3 scripts/performance/capture.py --capture "$TRACY_CAPTURE" \
  --output "$RUN_DIR/tracy" --metadata "$RUN_DIR/metadata.json" \
  --address 127.0.0.1 --port "$tracy_port" --seconds 14
adb -s "$ANDROID_SERIAL" forward --remove "tcp:$tracy_port"
```

待系统记录写完后取回数据。确认本地可解析后，可移除设备上的本次 trace。手动启动过采集服务时，对照 PID 文件和 `/proc/<pid>/cmdline`，仅结束本次启动的进程并移除其启动器和 PID 文件。恢复改过的设备属性到保存的原值（原为空时使用 `adb shell "setprop debug.graphics.gpu.profiler.perfetto ''"`），重新启动应用使驱动层卸载。安装过分析包时恢复原签名发行包并核对包指纹。[Perfetto 采集与分析](https://perfetto.dev/docs/getting-started/system-tracing)

```sh
wait "$recorder_pid" && adb -s "$ANDROID_SERIAL" pull "$remote_trace" "$RUN_DIR/system.pftrace"
```

## 离线读取与判断

在 Perfetto UI 打开系统 trace，在 **Query (SQL)** 中运行以下查询；也可下载官方主机工具，将单条查询保存为 `query.sql` 后执行 `trace_processor_shell -q query.sql "$RUN_DIR/system.pftrace"`。第一条列出实际返回样本的 GPU 计数及其单位；第二条按驱动进程、队列和阶段列出有效区间数量，以发现缺项或混入其他应用的阶段。[Perfetto 命令行工具](https://perfetto.dev/docs/analysis/trace-processor)

```sql
SELECT t.name, t.unit, count(*) AS samples
FROM counter c JOIN counter_track t ON c.track_id = t.id
WHERE t.type = 'gpu_counter'
GROUP BY t.id ORDER BY t.name;

SELECT p.name AS process, g.hw_queue_id, g.name AS stage, count(*) AS slices
FROM gpu_slice g LEFT JOIN process p ON p.upid = g.upid
WHERE g.dur > 0
GROUP BY p.name, g.hw_queue_id, g.name;
```

- FPS 取目标应用图层相邻的实际呈现间隔，报告完整间隔数、总时长、均值和 P95。驱动的 `Surface`、队列提交和显示刷新各有各的计数。CPU 函数热点用符号化 on-CPU 栈，线程阻塞时沿唤醒和 GPU 完成信号查看等待对象。
- 驱动缺少通道名称时，按同帧引擎 GPU 起始时间、队列次序与稳定句柄核对多个帧，保留对齐误差和样本数。对帧内同类阶段的时间区间取并集，避免将嵌套的 `Surface`、`Render`、load/store 重复相加。
- 设备级计数归属到通道时，只取两端都落在该通道的完整采样区间，报告覆盖率及按时长加权的均值。每片元成本按片元数量加权。核对厂商定义中百分比的分母，分别报告着色阶段占比、全核同时忙、纹理停顿、外存等待和实测速率。CPU 提交间隔、逻辑显存容量以及间接命令槽数均无法换算成某个着色函数的 GPU 毫秒数。[引擎指标口径](performance.md#统计口径)
