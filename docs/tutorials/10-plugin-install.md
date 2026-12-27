# 从管理后台安装插件

管理员可以在 Plugins 页面上传插件并立即激活。安装包会复制到数据库目录下的 `plugins/`，网关重启后自动恢复。

QuickJS 使用包含 `manifest.json` 和 `index.js` 的 ZIP。原生插件使用 ABI v1 DLL，可用 `plugin-sdk/scripts/package_native.ps1` 生成上传文件。后台卸载会等待当前 hook 调用结束，再销毁实例并释放 DLL。原生插件支持热卸载，QuickJS 插件支持热重载和卸载。已安装插件在下次启动时仍会按安装记录恢复。

上传操作要求管理员会话。QuickJS 网络清单取自 `manifest.json`，原生插件在进程内运行。

后台操作支持启用、停用和删除。停用只把插件标记为 disabled，保留安装文件，重启时也不会加载。删除会先卸载运行时，再删除安装文件和数据库记录。
