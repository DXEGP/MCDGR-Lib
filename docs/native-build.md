# GitHub Actions 原生构建

`.github/workflows/native-build.yml` 接收 MCDGR-Lib 的完整提交 SHA `revision`。工作流在 Windows Server 2025 的 Visual Studio 2026 镜像上递归检出 SDK 子模块，用 v145 构建 Release x64，并缓存 vcpkg 二进制包。打包脚本随调用的工作流版本固定，原生代码版本由 `revision` 独立指定。

Release x64 开启全程序优化和完整 LTCG 链接。保持 `MCDR.vcxproj` 中的 `LinkTimeCodeGeneration=UseLinkTimeCodeGeneration`。修改共享的 `CommandContext` 等结构后，增量 LTCG 可能沿用旧成员偏移，导致其他编译单元的内联调用访问错误地址。调试时让 DLL、PDB 与本轮完整链接匹配。

`mcdr-native` 产物保留项目相对路径。Illusion 将其下载到一个目录，再用 `mcdrNativeRoot` 和 `mcdrDependencyRoot` 指向该目录。根目录的 `native.json` 记录实际检出的 `revision` 和通过 `mcdrABIVersion` 导出函数读取的 `abi`。

产物包含 `target/x64_Release/MCDR.dll`、XeSS 运行库、Agility SDK、DXC 和对应许可证，以及 ImGui 许可证。用于调试的 `MCDR.pdb` 通过同一运行的 `mcdr-symbols` 单独下载。

故障排查时，在已构建的原生仓库旁准备一个新的产物路径，运行与 Actions 相同的打包脚本。

```powershell
pwsh -NoProfile -File ./scripts/stage-native.ps1 -SourceRoot . -Revision (git rev-parse HEAD) -Destination ../temp/mcdr-native
```
