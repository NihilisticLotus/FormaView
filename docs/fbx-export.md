# FBX 大批量导出、烘焙和断线恢复

以下为 MCP 工具的参数示例。请先设置 [MCP 连接](../README.md)，把示例路径换成授权范围内的绝对路径。输出目录需已存在。

## 一个骨架、多段动作

用 `plan_fbx_export` 合并同一套骨架的 PSA 动作。省略 `clip_ids` 表示全部片段；要选择一部分，先对 PSA 调用 `inspect_model`。骨骼记录默认严格匹配；以下烘焙策略不会放宽骨骼匹配。

```json
{
  "input": "D:/assets/hero.psk",
  "animation": "D:/assets/hero.psa",
  "output": "D:/exports/hero.fbx",
  "bake_policy": "bounded",
  "bake_memory_mib": 1024
}
```

- **默认策略**：桌面端、原生接口和手写原始计划默认 `strict`。三个 `plan_fbx_*` 便捷工具对 PSA 默认在预检中声明 `bounded`。后者包含 `fbx_bake_bounded` 潜在损失，只有明确接受后才能提交。需要严格精度时显式传 `"bake_policy": "strict"`。在桌面转换面板选择“烘焙精度”和“烘焙预算”。
- **精度**：只细分未通过检查的时间区间，并为剩余片段预留基本采样。两种策略首先以 0.0005 为目标，检查世界矩阵分量误差和蒙皮位置误差上界（源单位 cm）。遇到预算、键间距、数值精度或细分上限时，`bounded` 才允许使用检查值不超过 0.002 的结果。超过上限时不交付该文件。检查是对采样及区间内检验点的评估，不代表任意导入器都不会再次重采样。
- **预算**：`bake_memory_mib` 可省略（使用服务上限），显式设置时为 1–4096 的整数，不能超过服务上限。它限制单个输出的烘焙工作量估算，并非进程总内存限额。`max_sample_subdivisions` 默认自动；显式值为 1–16384 范围内的 2 的幂。设置过低可能无法通过精度检查。这些参数只用于 PSA。
- **结果**：在 `get_image_job` 的 `items[].result` 中查看 `precision_reduced_clips`、`dense_key_clips` 和 `notices`。每个 `clips[]` 含 `precision_reduced`、降级时的 `precision_limit`、`audited_world_matrix_error`、`audited_skin_position_bound` 和实际采样数量 `bake_samples`。预检报告的是可能损失，实际降级以导出结果为准。

若单文件仍超过预算，可改为一次预检多个文件。调用 **`plan_fbx_clips`**：

```json
{
  "input": "D:/assets/hero.psk",
  "animation": "D:/assets/hero.psa",
  "output_directory": "D:/exports",
  "clips_per_file": 8,
  "bake_policy": "strict"
}
```

同帧率的 35 个片段将按源顺序输出为 8、8、8、8、3 段的 5 个文件。帧率变化时另起文件。`clips_per_file` 默认 1，最多 4096。分组会改变输出文件名与数量，因此必须重新预检，不能在提交后擅自换成多个文件。遇到 `resource_limit` 时查看 `error.details` 的预算与下一步建议；原封不动重试通常无效。若单个片段也不符合要求，检查目标精度、允许的预算和源数据。

## 时间与 DCC 导入

- `GlobalSettings` 的帧率表示播放速率；标准帧率用对应模式，其他源值用自定义帧率。片段时长按源时间写入动画栈起止时间，全局时间范围覆盖这些栈，不把并列片段串接。PSA 末帧的保持时长也包含在内。
- 一个 FBX 只有一个全局帧率。混合帧率合并时使用第一个所选片段的速率，保留每段的秒数和源帧率，并提示 `fbx_shared_timeline_rate`。要求每段时间线帧率完全对应时，用 `plan_fbx_clips` 分组。
- `clips[].fps` 是播放帧率，`bake_fps` 是最高局部采样密度。不能用采样点数除以播放帧率来估算时长。`fbx_dense_keys` 提醒存在间距不超过 0.01 个时间线帧的键；请使用能保留子帧的导入器，避免导入时自动合键或取整。

## 大批静态网格

调用 **`plan_fbx_batch`**。已有小批路径列表时传入 `inputs`，按目录分页时改用：

```json
{
  "source_root": "D:/assets/meshes",
  "source_format": "psk",
  "output_directory": "D:/exports",
  "include_animations": false,
  "recursive": true,
  "page_size": 256,
  "conflict": "skip"
}
```

1. 目录分页必须关闭动画；支持 `psk`、`pskx`、`fbx`、`obj`、`pmx`、`gltf`、`glb`、`vrm`，一次一种。输入和输出目录树不能重叠。保留相对目录结构；自定义命名模板请使用显式路径列表。
2. 每页 1–512 项，默认 256。单次扫描限 100000 个目录项、512 个目录及 32 MiB 路径预算；更大的目录请分子树处理。检查返回的 `directory_page` 和拒绝统计，不要把未接受的文件计入成功数。
3. 每页只需一份计划。审核、提交并核对结果后，把 `directory_page.next_offset` 作为下一次的 `page_offset`，同时带上原 `membership_digest`，其余参数不变。若 `next_offset` 为 null 则结束。成员变化时会返回 `input_changed`，重新从首页开始，使用 `skip` 避免覆盖。成员摘要不替代提交时的文件内容核验。
4. 预检不再重复序列化静态 FBX；编码错误仍可能发生在写入阶段，请核对每项状态。仅看进度时传 `summary_only=true`，查看详情时用 `offset` / `limit` 翻页。

### 不想手动翻页：批量命令行示例

仓库的 `tools/mcp/fbx_folder.py` 是可选的 Windows 客户端，使用 Python 3.10+ 标准库，无需另外安装 MCP SDK。运行时使用已经安装的 FormaView MCP。示例中的 `scope.json` 需要授权以下两个独立的目录；请在输入、输出目录之外选择一个未使用的清单文件名。

```powershell
$opts = @('--adapter', 'C:/Program Files/FormaView/mcp/formaview-mcp.exe',
          '--scope', 'D:/work/scope.json', '--review', 'D:/work/review.json')
py -3 tools/mcp/fbx_folder.py @opts plan --input 'D:/assets/meshes' --output 'D:/exports' --format psk
# 查看 review.json 中的输出路径、拒绝统计、损失和跳过项，再复制上一步打印的摘要。
py -3 tools/mcp/fbx_folder.py @opts submit --confirm '清单的 SHA256'
```

`plan` 递归预检所有页，不写出 FBX。仅当接受清单中的预检损失时才给 `submit` 增加 `--accept-losses`。客户端断线后，保留清单和原 scope 文件，重复相同的提交命令可取回已提交的作业并继续后续页。已有输出只跳过，不能据此断定它们与新源文件一致。输入内容改变、进程崩溃或实际写入失败时先检查报告中的作业 ID，按下节恢复，不会擅自覆盖。

## 预检、提交与恢复

1. 保存预检返回的 `plan_id`。用 `get_image_plan(plan_id=...)` 等到 `ready`，逐页检查输出路径、冲突处理和损失。
2. 确认后调用 `submit_image_job`，传原 `plan_id`、`approval_digest` 和本次固定的 `idempotency_key`。只有明确接受损失时才传 `acknowledge_losses=true`。保存返回的 `job_id`，用 `get_image_job(job_id=...)` 查询。一次提交响应丢失时先查任务，必要时用完全相同的提交参数和幂等键取回结果，不要用新键反复提交。
3. 普通 stdio 断开不会取消工作。用同一 Windows 用户和相同完整 `--scope` 配置（或 `FORMAVIEW_DESKTOP_SCOPE`）重连即可继续查询；使用 `--connect` 时连回同一桌面任务服务。可用 `list_image_jobs(kind="plan")` 或 `list_image_jobs(kind="job")` 找回 ID。不要改变授权目录、覆盖权限或策略版本。
4. 原生进程异常退出不同于客户端断线。预检状态为 `interrupted` 时调用 `retry_image_plan(plan_id=...)`；写入任务中断先核对磁盘上可能已写出的文件，再用 `retry_image_plan(job_id=...)` 为未完成项创建新计划。两者均需重新确认，不会自动重写。

## 验证入口

使用项目的 MCP 测试 Python 环境，`--adapter` 指向本次打包的 `mcp/formaview-mcp.exe`，每组用新的输出目录。测试只生成合成数据。

```powershell
python tests/fbx_feedback_mcp_tests.py --adapter $adapter --output out/check-rig --bones 128 --mib 256 --offline
python tests/mcp_export_recovery_tests.py --adapter $adapter --output out/check-reconnect
python tests/mcp_folder_helper_tests.py --adapter $adapter --output out/check-folder-client
python tests/mcp_static_fbx_tests.py --adapter $adapter --output out/check-static --format psk --count 128 --page-size 128 --all-pages
```
