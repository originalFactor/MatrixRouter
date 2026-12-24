# 教程 1：构建与首次启动

目标：从源码构建网关，启动并登录管理后台。

## 1. 环境

- Windows x64，MSVC Build Tools、CMake ≥ 3.21、Ninja、Python 3、Node.js ≥ 20、vcpkg 依赖（`vcpkg_installed/x64-windows`）。

## 2. 安装与构建

```powershell
# 安装 vcpkg 依赖与前端 npm 依赖
powershell -ExecutionPolicy Bypass -File .\manage.ps1 setup

# 构建前端 + 后端（前端资源与迁移会嵌入二进制）
powershell -ExecutionPolicy Bypass -File .\manage.ps1 build
```

产物：`build/matrixrouter.exe`、`build/backend_tests.exe`、`build/gw_example_c.dll`、`build/gw_example_cpp.dll`。

## 3. 启动

```powershell
# 首次启动设置管理员密码（仅当 users 表为空时生效）
$env:MATRIXROUTER_ADMIN_PASSWORD = "ChangeMe-Strong-Password!"

# 启动（默认读取 config.example.json；也可用 --config config.json）
.\build\matrixrouter.exe --config config.example.json
```

说明：

- 默认监听 `127.0.0.1:8080`，数据库 `data/matrixrouter.db`，主密钥文件 `data/master.key`（不存在时自动生成）。
- 启动时自动执行内嵌 SQLite 迁移；日志输出监听地址、迁移结果与插件加载结果（不含密钥）。
- 配置、环境变量与目录边界见 [`docs/deployment.md`](../deployment.md)。

## 4. 登录后台

打开 `http://127.0.0.1:8080/dashboard`，用户名 `admin`，密码即上面的环境变量值。

## 5. 健康检查

```powershell
curl http://127.0.0.1:8080/health
```

返回服务状态。完成。下一步：[教程 2：供应商与定价](02-provider-and-pricing.md)。
