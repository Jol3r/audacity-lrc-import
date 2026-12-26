# Audacity LRC 歌词导入

将 `.lrc` 文件拖入 Windows 版 Audacity 4.0.2 的工程，即可生成以文件名命名的标签轨道。每句歌词对应一个时间区间，也可以从工具菜单选择文件。

## 一键安装或升级 · Windows x64

**[下载安装包 ZIP](https://github.com/Jol3r/audacity-lrc-import/releases/download/v1.0.3/audacity-lrc-import-1.0.3-win64-installer.zip)** · [版本说明和校验值](https://github.com/Jol3r/audacity-lrc-import/releases/tag/v1.0.3)

1. 保存工程并完全退出 Audacity，包括其他打开的实例。
2. 将安装包 **全部解压** 到本地文件夹。请下载文件名以 `-installer.zip` 结尾的附件。GitHub 自动生成的 Source code 包没有编译好的 DLL。
3. 双击解压文件夹中的 **`Install.cmd`**。看到成功提示后，从资源管理器重新打开 Audacity，新建工程并拖入 `examples\sample.lrc`。

安装器只为当前 Windows 用户配置插件，无需管理员权限、联网、Node.js 或编译器。它会核对四个运行文件的 SHA-256，并完成以下操作。

| 项目 | 安装结果 |
| --- | --- |
| 扩展 | 将清单、两个 JS 文件和原生 DLL 安装到 `%LOCALAPPDATA%\Audacity\Audacity4\extensions\lrc-lyrics-import\` |
| 环境变量 | 把扩展专用 DLL 目录加入用户的 `AUDACITY_MODULES_PATH`，保留已有目录 |
| 模块 | 在 `%APPDATA%\Audacity\Audacity4.ini` 中启用 `lrc_import`，记录 DLL 路径和修改时间 |
| 快捷键 | 在 `%LOCALAPPDATA%\Audacity\Audacity4\shortcuts.xml` 中绑定 `Ctrl+Alt+Shift+L`，供拖放触发导入 |

若其他操作已占用快捷键，安装器会停止。请先在 Audacity 中解决冲突，再退出软件重新安装。安装不会自动关闭工程或启动 Audacity。双击入口只对本次运行的 PowerShell 进程指定执行策略，不改动系统或用户的策略设置。

**备份与恢复**　安装器把将要替换的文件和需要更改的用户环境变量原值备份到 `%LOCALAPPDATA%\Audacity\Audacity4\lrc-lyrics-import-backup\` 下的时间戳目录。写入或校验失败时会尝试自动回滚。若提示回滚失败，请保留安装窗口中列出的备份，再根据提示恢复对应文件。安装内容一致时，重复运行不会新建备份。

扩展包含在 Audacity 进程里运行的原生 DLL。请只使用可信来源的安装包。v1.0.3 更新了安装流程，沿用 v1.0.2 的原生 DLL。

## 快速检查

新建一个空白工程，导入 [sample.lrc](examples/sample.lrc)。应出现名为 `sample` 的标签轨道。

| 标签 | 开始 | 结束 |
| --- | ---: | ---: |
| 第一个标签 | 0.50 秒 | 2.00 秒 |
| 第二个标签 | 2.00 秒 | 4.00 秒 |
| 第三个标签 | 4.00 秒 | 5.00 秒 |

最后一行只有时间戳，用来结束第三个标签。导入完成后按一次 `Ctrl+Z` 可以撤销本次导入。

## 手动安装（可选）

使用一键安装的用户可以跳过本节。

### 菜单导入

1. 下载 [手动安装包 .mext](https://github.com/Jol3r/audacity-lrc-import/releases/download/v1.0.3/audacity-lrc-import-1.0.3-win64.mext)，完全退出 Audacity。升级前请备份旧扩展及下文提到的配置文件。
2. 用 ZIP 解压工具将包内文件解压到 `%LOCALAPPDATA%\Audacity\Audacity4\extensions\lrc-lyrics-import\`。该目录下须直接包含 `manifest.json`、`main.js`、`lrc.js` 和 `platform\windows\x86_64\lrc_import.dll`。
3. 启动 Audacity，新建或打开工程，选择 **工具 → 导入 LRC 歌词…**。只使用菜单时，到这里即可。

### 启动后直接拖放

拖放需要一个快捷键绑定和一个已启用的原生模块。扩展和模块共用上面的同一个 DLL，避免分开保存待导入的文件列表。

1. 退出 Audacity。在 `%LOCALAPPDATA%\Audacity\Audacity4\shortcuts.xml` 中为扩展导入动作绑定 `Ctrl+Alt+Shift+L`。已有文件时仅合并 [示例](docs/shortcuts-binding-example.xml) 中的 `<SC>` 节点，并确认没有快捷键冲突。没有文件时可复制示例并改名为 `shortcuts.xml`。
2. 在 Windows 当前用户的环境变量 `AUDACITY_MODULES_PATH` 中加入已安装扩展的 `platform\windows\x86_64` **绝对路径**。请从资源管理器复制完整路径。保留原有目录，各目录用分号分隔。Audacity 会扫描目录里的 DLL，因此仅添加此专用目录。
3. 从资源管理器启动并退出 Audacity，让它记录新模块。备份并打开 `%APPDATA%\Audacity\Audacity4.ini`。核对 `[ModulePath]` 下的 `lrc_import` 路径指向该 DLL，`[ModuleDateTime]` 下有对应的文件修改时间。确认文件可信后，在 `[Module]` 下将 `lrc_import=4`（新模块）改为 `lrc_import=1`（启用）。请勿修改其他模块或强行启用标记为加载失败的文件。
4. 再次启动 Audacity，进入工程后，直接把示例文件从资源管理器拖到轨道区域。无需提前按快捷键，插件会在接到文件后自动触发已绑定的动作。

更新 DLL 可能使模块因修改时间变化而回到新模块状态。若拖放只在手动导入后生效，请依次检查模块目录、启用状态和快捷键。关闭自动加载时，退出 Audacity，将该模块设为 `0` 并从环境变量中仅移除本扩展目录。完整卸载时再移除本扩展的快捷键条目和扩展目录。

### 有时拖放没反应

Windows 上，已运行的启动器可能仍保留设置环境变量之前的值。先保存工程，完全退出 Audacity，重新打开原来的启动器，或直接从资源管理器打开平时使用的 `Audacity4.exe`。安装了多份 Audacity 时，请核对程序路径。不要把 DLL 再复制一份到另一个模块目录，否则负责拖放和读取文件列表的代码可能不会共享同一份数据。

在 Windows 版 Audacity 4.0.2 的一次实际拖放测试中，工程内 36 条标签的文字、开始和结束时间与原文件逐条一致。另一次从不同入口启动时未触发导入。遇到此情况，请先检查上述路径和加载条件。

若原启动器一直没有继承模块路径，可用随包附带的 [PowerShell 辅助脚本](tools/Start-AudacityLrc.ps1)。它适用于已按上面步骤启用模块的用户。在解压目录打开 PowerShell，先运行只读检查。

```powershell
$exe = 'C:\Program Files\Audacity 4\bin\Audacity4.exe'
.\tools\Start-AudacityLrc.ps1 -AudacityExe $exe -CheckOnly
```

将 `$exe` 改为实际使用的程序路径。检查通过后，先保存工作并退出所有 Audacity 实例，再在同一个 PowerShell 窗口运行下面的命令。

```powershell
.\tools\Start-AudacityLrc.ps1 -AudacityExe $exe
```

该脚本只向这次启动的子进程补充模块目录，保留已有模块路径。它不会修改系统或用户环境变量、快捷键和模块启用项，也不会关闭已运行的 Audacity。平时能直接拖入歌词时无需使用它。

## 导入规则与限制

- 时间戳支持 1 到 3 位小数。一行有多个时间戳时会分别创建标签。支持 `[offset:毫秒]`，正值提前，负值延后。
- 标签结束时间取下一时间戳。最后一句缺少结束时间时按相邻时间戳间隔估算，没有可用间隔时默认 5 秒。需要准确收尾时请补一个空时间戳。
- 开头连续的短行含冒号时会当作署名跳过。逐字时间标记会被去掉。同一时刻有多行时可能出现零时长标签。
- 同批拖入多个 LRC 时共用一个撤销步骤。混合拖入歌词和音频时只导入歌词。请另行拖入音频。
- Audacity 4.0.2 有时不会立即更新标签面板。插件会发送系统级撤销和重做快捷键刷新界面。**请等结果框出现再切换窗口或继续编辑**，避免按键作用到其他窗口。自定义过撤销和重做键位时，自动刷新可能失效。
- 拖放仅处理工程主窗口。启动模块在 GUI 线程中等待 Qt 窗口和 OLE 拖放目标就绪，非 LRC 拖放转交给原目标。此实现依赖当前 Windows 和 Audacity 的窗口行为，未验证其他平台或 Audacity 版本。

## 构建和测试

源码仓库不含编译产物。使用 MinGW-w64 GCC 和 Node.js，在仓库根目录的 PowerShell 中运行以下命令。

```powershell
.\build.cmd
node tests/lrc.test.js
New-Item -ItemType Directory -Force -Path build | Out-Null
gcc -std=c11 -O2 -Wall -Wextra -Werror -DLRC_IMPORT_TEST_HOOKS -shared -static-libgcc -o build\lrc_import_test.dll native\lrc_import.c -lole32 -loleaut32 -luuid -lshlwapi -luser32 -lshell32
gcc -std=c11 -O2 -Wall -Wextra -Werror -municode -o build\native_drop_test.exe tests\native_drop_test.c -lole32 -luuid -lshell32 -luser32
.\build\native_drop_test.exe .\build\lrc_import_test.dll
```

测试 DLL 只在独立进程的模拟窗口上使用。正式打包使用 `build.cmd` 生成的 `platform\windows\x86_64\lrc_import.dll`。以下命令使用 Python 3.9+ 和 Windows PowerShell 5.1，在 `dist` 下生成安装包并测试解压后的脚本。

```powershell
python tools/package.py
Expand-Archive -LiteralPath dist/audacity-lrc-import-1.0.3-win64-installer.zip -DestinationPath build/check -Force
python tests/install_test.py build/check/audacity-lrc-import-1.0.3-win64
```

## 许可

采用 [MIT + NO CLAUDE（MITNC-1.0）](LICENSE)，标识为 `LicenseRef-MITNC-1.0`。适用范围与排除条款见随附许可证。[上游版本](https://github.com/the-shop/mitnc/blob/5230ebdd3ca877695d18482a0c079fd1074df595/LICENSE)

本项目为第三方扩展，与 Audacity 官方无隶属关系。
