# 会话启动改造说明（SESSION_PATCH）

要让 LinuxHub 启动 lite-desktop 而不是 gnome-shell，需要改一处运行时逻辑。
本文精确定位代码位置，供真机集成时操作。

## 背景：会话脚本是运行时生成的

LinuxHub 不把会话脚本写死在仓库里，而是在容器初始化时由 Kotlin 代码**动态生成**，
写到 rootfs 的 `.doro-ubuntu-session-v2`，然后以 husk 用户执行。生成入口：

- `app/src/main/java/com/doro/terminal/shell/linux/GnomeDesktopCompatibility.kt`
  - `sessionScript(...)` (约 88 行) → 优先调用 Rust：`RustSessionControl.sessionScript(...)`
  - `legacySessionScript(...)` (约 344 行) → 兜底路径，含真正的 `exec /usr/bin/gnome-shell`

gnome-shell 启动的关键代码（实测定位）：

| 行号（约） | 内容 | 作用 |
|---|---|---|
| 161 | `exec /usr/bin/gnome-shell --x11 --replace --mode=$SHELL_MODE` | X11 模式启动 |
| 168 | `export HUSK_WD_SOCKET=...` | 注入 WD socket 路径 |
| 170 | `exec /usr/bin/gnome-shell --wayland $X11F --mode=$SHELL_MODE` | Wayland/WD 模式启动 |
| 172 | `XDG_SESSION_TYPE=x11` → `wayland` | 会话类型 |

`HUSK_WD_SOCKET` 的值来自 `com.doro.terminal.shell.wd.WdBridge.GUEST_SOCKET`，
lite-desktop 沿用同一个 socket，无需改动宿主侧。

## 改造方案（二选一）

### 方案 A：改 Kotlin 生成逻辑（推荐，最干净）

在 `GnomeDesktopCompatibility.kt` 里，把会话脚本生成结果中的 gnome-shell 启动命令替换为
lite-desktop。最小改动是在 `sessionScript()` 返回前对脚本字符串做一次替换：

```kotlin
fun sessionScript(...): String {
    val script = /* 原有生成逻辑 */
    // >>> lite-desktop: 用自研 compositor 替换 gnome-shell <<<
    return if (BuildConfig.LITE_DESKTOP) {
        script.replace(
            Regex("exec /usr/bin/gnome-shell[^\\n]*"),
            "exec /opt/lite-desktop/bin/lite-desktop \"\$HUSK_WD_SOCKET\""
        )
    } else script
}
```

并在 `build.gradle.kts` 增加构建开关：

```kotlin
buildConfigField("boolean", "LITE_DESKTOP", "true")
```

这样保留了原有的 socket 注入、XDG_RUNTIME_DIR、用户环境变量设置，只换掉最后的 exec。

### 方案 B：只改会话脚本模板（不改 Kotlin）

若不想动 Kotlin 源码，可在容器初始化完成后、会话脚本执行前，
用 `sed` 覆写生成的 `.doro-ubuntu-session-v2`：

```sh
sed -i 's|exec /usr/bin/gnome-shell[^\n]*|exec /opt/lite-desktop/bin/lite-desktop "$HUSK_WD_SOCKET"|' \
    /rootfs/.doro-ubuntu-session-v2
```

缺点：位置/时机要对，不如方案 A 稳。

## 注意事项

1. **保留 pipewire 和 GPU 驱动**：lite-desktop 第一版不需要它们，但不要从镜像里删，
   后续接真实应用/音频时可能要用。只禁用 gnome-shell/mutter 的**自启**即可。
2. **HUSK_WD_SOCKET 必须一致**：宿主 `WdBridge` 和 guest compositor 必须用同一个路径，
   否则连不上。默认 `/run/husk/display.sock`。
3. **consumer 就绪时序**：骨架里 `poll_buffer_ready()` 带超时并在 consumer 丢失时等待重连，
   所以即使 compositor 比宿主 daemon 先启动，也不会崩，会等到消费者出现。

## 验证清单

- [ ] 二进制已放到 `/opt/lite-desktop/bin/lite-desktop` 且可执行
- [ ] 会话脚本最终 exec 行指向 lite-desktop
- [ ] `$HUSK_WD_SOCKET` 在会话环境里已设置
- [ ] `logcat` 能看到 `[lite-desktop] screen WxH ...` 日志（说明连上 daemon 且拿到屏幕信息）
- [ ] 屏幕出现初始画面（状态栏 + 卡片 + dock）
- [ ] 拖动标题栏窗口随之移动
