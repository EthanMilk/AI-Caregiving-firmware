# Otto 表情指令

42 个动画文件对应 21 种表情的浅色、深色版本。唤醒设备后，可以说“播放浅色开心”
或“播放深色眨眼”。中文名称和资源 ID 都可以交给 `self.screen.play_animation`。
不带颜色的中文名称（例如“开心”）使用浅色版本。

| 表情 | 浅色指令 / ID | 深色指令 / ID |
| --- | --- | --- |
| 待机 | 浅色待机 / `neutral` | 深色待机 / `dark_neutral` |
| 开心 | 浅色开心 / `happy` | 深色开心 / `dark_happy` |
| 大笑 | 浅色大笑 / `laughing` | 深色大笑 / `dark_laughing` |
| 搞怪 | 浅色搞怪 / `funny` | 深色搞怪 / `dark_funny` |
| 难过 | 浅色难过 / `sad` | 深色难过 / `dark_sad` |
| 生气 | 浅色生气 / `angry` | 深色生气 / `dark_angry` |
| 哭泣 | 浅色哭泣 / `crying` | 深色哭泣 / `dark_crying` |
| 爱心 | 浅色爱心 / `loving` | 深色爱心 / `dark_loving` |
| 害羞 | 浅色害羞 / `embarrassed` | 深色害羞 / `dark_embarrassed` |
| 惊讶 | 浅色惊讶 / `surprised` | 深色惊讶 / `dark_surprised` |
| 震惊 | 浅色震惊 / `shocked` | 深色震惊 / `dark_shocked` |
| 思考 | 浅色思考 / `thinking` | 深色思考 / `dark_thinking` |
| 眨眼 | 浅色眨眼 / `winking` | 深色眨眼 / `dark_winking` |
| 耍酷 | 浅色耍酷 / `cool` | 深色耍酷 / `dark_cool` |
| 放松 | 浅色放松 / `relaxed` | 深色放松 / `dark_relaxed` |
| 美味 | 浅色美味 / `delicious` | 深色美味 / `dark_delicious` |
| 亲亲 | 浅色亲亲 / `kissy` | 深色亲亲 / `dark_kissy` |
| 自信 | 浅色自信 / `confident` | 深色自信 / `dark_confident` |
| 困倦 | 浅色困倦 / `sleepy` | 深色困倦 / `dark_sleepy` |
| 傻笑 | 浅色傻笑 / `silly` | 深色傻笑 / `dark_silly` |
| 困惑 | 浅色困惑 / `confused` | 深色困惑 / `dark_confused` |

每次播放完整一轮，再恢复当前待机、聆听、思考或对话表情。可以说“恢复自动表情”
提前结束手动播放。重复同一指令会从第一帧重新播放。指定颜色只作用于这次动画，
不修改保存的界面主题。“待机”“困倦”等名称只选择画面，不改变设备运行状态。
相机照片显示期间、配网、升级或错误状态下，播放请求返回失败；系统提示可以中断动画。

语音指令通过当前服务端的 ASR、模型和设备 MCP 工具执行，需要联网并支持工具调用。
42 条表情指令不是离线唤醒词；本地唤醒词为“元仔”。服务端对中文指令的选择、
实际屏幕播放及噪声环境下识别仍需烧录后联调。本次仅完成固件实现与编译验证。

## MCP 调用

播放：`self.screen.play_animation`，参数例如 `{"animation":"深色开心"}`
或 `{"animation":"dark_happy"}`。只接受表中名称和 ID，字符串最多 64 字节。

查询：`self.screen.list_animations`，无需参数，返回 42 项 `id` 和中文 `command`。

恢复：`self.screen.reset_animation`，无需参数，回到自动表情。

设备通过既有 MCP 传输注册这些工具，WebSocket 与 MQTT/UDP 使用相同工具处理逻辑。
工具回调由 MCP 调度器安排到应用任务，在显示锁下更新画面。
