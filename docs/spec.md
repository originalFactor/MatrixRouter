# MatrixRouter 系统规格（Spec）

状态：设计基线；实现前仍需关闭“开放决策”章节中的项目。

## 1. 目标与范围

MatrixRouter 是独立的多供应商、多用户 AI 网关，不兼容 Magpie/OpenCode 插件协议。目标是统一接入 OpenAI Responses、OpenAI Chat Completions、Anthropic Messages，提供协议转换、供应商路由、key 池、故障处理、上下文压缩、用量/计费和管理界面。

### 目标

- C++ 高并发网关进程，HTTP/WebSocket 服务采用 Drogon。
- Vue.js 管理后台，管理用户、供应商、上游密钥、配额/余额、调用量与 24 小时统计图。
- Node sidecar 保留签到与余额查询能力，通过受限本机接口向主进程回写状态。
- 可信原生插件使用自有 C ABI；不运行脚本插件。
- 首发按单节点、单实例部署设计。

### 非目标

- 不兼容 Magpie/OpenCode 插件 API。
- 首发不提供不可信原生插件的沙箱。C ABI capability 只约束宿主 API，不构成进程内安全边界。
- 不承诺插件在线热卸载。
- 不在尚未定下性能指标前承诺具体并发量或延迟数字。

## 2. 已确认决策

| 主题 | 决策 |
|---|---|
| 部署拓扑 | 首发单节点、单实例 |
| 核心存储 | SQLite 为首发默认候选；数据访问经 Repository/事务边界，为未来迁移保留空间 |
| 用户准入 | 管理员创建或邀请；首发不开放自助注册 |
| 计费职责 | 网关向用户计费；供应商实际成本与用户账单分开记录 |
| 扣费形态 | 预付余额；请求开始前预留，结束后按实际 usage 结算并释放差额 |
| 会话 | 网关持久化会话历史并跨请求压缩 |
| 会话默认保留期 | 1 天；会话清理不得级联删除账单或审计数据 |
| 插件调用 | v1 仅同步 hooks；v1 不包含 PAUSE/continuation/resume API |
| WebSocket | 首发要求客户端协议与供应商协议之间跨协议转换 |
| 前端交付 | Vue 管理 UI；“单二进制”口径为一个 C++ 网关可执行文件，前端构建产物可嵌入；Node sidecar、插件与数据仍独立交付 |

## 3. 系统架构与模块边界

```mermaid
flowchart TB
    Client[API 客户端] --> Ingress[Drogon HTTP / SSE / WebSocket 接入]
    Admin[Vue 管理后台] --> Control[管理 API]
    Ingress --> Identity[身份认证]
    Identity --> Admission[额度预留与限流]
    Admission --> Executor[请求执行器]
    Executor --> Protocol[协议解析/转换]
    Executor --> Routing[候选生成与调度]
    Routing --> Transport[上游传输适配]
    Transport --> Provider[供应商 API]
    Executor --> Plugins[可信 C ABI 插件]
    Executor --> Session[会话与上下文压缩]
    Executor --> Accounting[用量与账单结算]
    Control --> Store[(SQLite / Repository)]
    Executor --> Store
    Sidecar[Node 签到/余额 sidecar] <--> LocalAPI[受限本机接口]
    LocalAPI --> Store
```

模块职责：

- **ingress**：接入协议、请求大小限制、SSE/WS 生命周期及断连感知。
- **identity/admission**：客户端 API key 校验、管理员账户权限、并发限制、余额预留。
- **execution**：请求/attempt 状态机、截止时间、取消传播、终态统一结算。
- **protocol**：三种 HTTP 协议的解析、编码、事件归一化和跨协议映射。
- **provider/routing**：模板、账户、模型能力、key 池、候选集、路由策略、冷却与故障切换。
- **transport**：上游 HTTP、SSE、WebSocket 的连接、增量读取、背压和取消适配。
- **compaction/session**：持久化会话、历史规划、协议特定压缩与状态提交。
- **accounting**：预付余额、价格表快照、usage、成本与用户账单分录。
- **plugins**：动态库加载、ABI 协商、capability 授权、同步 phase hooks 和审计。
- **sidecar**：签到调度、余额查询、任务状态持久化和主进程回写。

## 4. 数据模型

主键建议采用稳定 ID（如 UUID/ULID）；具体格式待实现阶段统一。时间戳统一保存 UTC，UI 按用户/管理员选定时区展示。

### 4.1 核心实体

- `users`: `id`, `status`, `created_at`; 登录标识和角色结构待决。
- `user_credentials`: 网关 API key 的 hash、展示 prefix、状态、创建/最后使用时间；明文只在创建时返回。
- `provider_templates`: 协议、基础 URL、模型映射、能力声明及配置版本；不保存账户密钥。
- `provider_accounts`: 供应商账户/端点、模板引用、优先级、权重、状态与非秘密配置。
- `provider_keys`: 上游密钥密文、账户引用、状态、权重、冷却时间及最近错误；原始密钥不写请求日志。
- `routing_policies`: 全局/用户/模型范围、候选约束、顺序和重试策略。
- `quota_policies`: 并发、请求数、token、余额或周期限制；首发余额为预付模型。
- `wallet_accounts`: 用户余额、币种/计价单位与状态。
- `wallet_ledger`: 不可变分录，记录预留、扣款、释放、调整、幂等键和关联请求；余额变更必须事务化。
- `price_versions`: 生效区间、模型/供应商费率、输入/输出/缓存 token 费率及计价单位。
- `sessions`: 用户归属、协议/模型元数据、状态、创建/更新时间、过期时间。
- `session_messages`: 会话消息/事件内容、顺序、来源和敏感数据策略；默认会话保留 1 天。
- `request_records`: 用户、credential、模型、协议、状态、时间、trace ID 和终态原因。
- `request_attempts`: 每次上游尝试、账户/key 引用、attempt 序号、状态、HTTP 状态和错误类别。
- `usage_records`: 供应商 usage、网关估算 usage、来源标记、价格版本和供应商成本快照。
- `billing_records`: 用户实际扣费、价格版本、币种/单位、退款/调整关联；与 provider cost 分离。
- `audit_events`: 管理员、动作、对象、配置版本和时间；不能包含原始密钥或完整敏感 prompt。

### 4.2 账务不变量

1. 每次预留/扣费/释放都带幂等键并通过事务处理。
2. 供应商成本、供应商返回的 usage、网关估算 usage、用户账单必须有独立来源字段，不混为一个值。
3. 费用按请求发生时的 `price_version` 计算；后续费率变更不回写历史账单。
4. 失败或取消请求也按实际已产生 usage 的计费政策结算；未用预留释放。
5. 会话过期删除只作用于会话数据，不级联删除 usage、billing 或 audit。

## 5. 请求执行与流式契约

### 5.1 请求阶段

1. 认证网关 API key，校验输入大小、协议、模型与请求截止时间。
2. 为 request 分配 ID；原子预留预付余额和并发槽位。
3. 执行同步 `on_request` 插件 hook。
4. 根据用户路由策略、模型能力、供应商健康状态和 key 状态生成候选。
5. 执行同步 `on_upstream_select`；插件只能从宿主提供的候选中选择，宿主必须验证索引和策略权限。
6. 转换请求并创建 attempt；发起上游请求。
7. 增量解码上游响应/事件并转换成客户端协议；同步执行允许的响应观察 hook。
8. 成功、失败、取消或部分失败都进入统一终态结算；写 usage/账务分录并释放资源。

### 5.2 重试与提交边界

- HTTP/SSE：在任何响应头或事件已对客户端可见之前，只有可安全重放且错误分类允许的请求才可切换候选。
- 一旦开始向客户端输出流，后续上游故障只能以当前协议允许的终止错误/结束事件结束；不能透明切换供应商。
- WebSocket：握手与双向事件转发开始后，连接已提交；不能把已有会话无缝迁移至另一供应商。断线重连恢复不属于已确认能力，仍待定。
- 非幂等上游请求的重放、供应商已处理但响应丢失时的重复调用及计费风险，必须按供应商能力和错误类别显式策略处理。

### 5.3 背压与取消

- 每连接的上游读取缓冲、下游写队列及单 chunk 大小都有硬上限。
- 慢客户端必须触发上游暂停/限速，或按明确策略终止；不得无限堆积内存。
- 客户端断连、截止时间到期、服务关停都传播取消到上游，并收敛到一次终态结算。
- Drogon/Trantor 的具体上游增量读取、暂停、取消接口必须通过固定版本的技术验证。普通响应回调和 push 式 stream API 不应被误认为已提供端到端背压。
- 若框架接口无法满足要求，需批准使用额外上游客户端或低层适配；不能以无界队列补偿。

## 6. 协议与会话

- 统一支持 OpenAI Responses、Chat Completions、Anthropic Messages 的请求/响应转换。
- 每个模型/供应商能力声明应明确支持的工具调用、JSON mode、reasoning、多模态和原生压缩能力。
- 不支持字段的拒绝/忽略/透传策略需要按字段类别定义，禁止静默破坏工具调用边界。
- WebSocket 首发范围包含跨协议转换；需定义双向事件映射、未知事件、错误事件、终止事件及供应商能力不足的行为。
- 会话状态按用户和 session 隔离。压缩只在安全边界内进行，不拆散工具调用/结果对、不重写不透明内容；只在终端成功后提交会话状态。
- 会话默认保存 1 天；删除策略、备份中的到期数据处理和用户删除流程仍待明确。

## 7. 插件 ABI v1 规格

### 7.1 设计约束

- 单一导出符号 `gw_entry`；通过 `get_factory` 获取插件 factory。
- 纯 C ABI，所有跨边界结构体首字段为 `abi_version`、`struct_size`；字段只允许尾部追加。
- ABI major 不同拒绝加载；minor 兼容由结构体大小和字段能力判断。
- 禁止 STL、C++ 异常、RTTI 对象和宿主私有对象跨边界。
- 插件实例 root context 与每请求 context 分离。
- 插件默认并发调用，必须线程安全；所有同步 hook 必须快速返回，不得阻塞 event loop。
- v1 不提供 `PAUSE`、continuation 或异步恢复。

### 7.2 入口与表关系

```text
gw_entry
  └─ get_factory(factory_id)
       ├─ get_descriptor()
       └─ create_instance(config)
            └─ gw_plugin_instance
                 ├─ plugin_data (插件拥有)
                 ├─ hooks (插件提供，宿主只读调用)
                 └─ destroy()
```

`gw_host_api` 至少提供日志、受限配置读取、request-private KV、指标及按 extension ID/revision 查询扩展。插件实例返回 `hooks` 表，含 `on_request`、`on_upstream_select`、`on_response_chunk`、`on_log`；同步返回 continue/abort 和错误状态。上游选择回调通过独立 `out_selected_index` 返回选择结果，不修改只读候选列表。

头文件/实现必须落实下列所有权：输入 string/bytes 为调用期间借用；插件保留数据必须自行复制；宿主不释放插件分配内存；如未来需要跨边界返回可变内存，另加 allocator/free 成对接口。回调返回后不再保留借用指针。

### 7.3 Capability 与失败策略

初版能力位可包括日志、指标、request-private KV、候选选择、请求头修改、响应观察。descriptor 声明请求的 capability，管理员授权后宿主提供相应 API。Capability 不是安全沙箱；原生插件仍能访问进程权限，核心必须独立执行用户、路由与密钥隔离。

默认失败策略建议：鉴权/策略类 fail-closed，纯观测类 fail-open；最终策略由宿主配置收紧。插件不能把宿主策略改宽松。宿主记录插件 ID、版本、授权能力、耗时与错误。

### 7.4 线程与卸载

- 同一实例的 hooks 可由多个请求线程并发调用。
- 不得在 Drogon event-loop 执行可能阻塞的工作；首版 hooks 同步但需有耗时监控阈值。
- 原生代码卡死不能安全强制终止；超时监控只能告警/拒绝后续调用，隔离需未来 WASM 或子进程方案。
- 卸载顺序：停止新调用，等待活动回调退出，销毁实例，再调用库 deinit，最后卸载动态库。首版只在启动/受控重启加载更新，不承诺热卸载。

## 8. 安全与隐私要求

- 客户端 API key 仅存 hash；供应商 key 加密存储，密钥材料不进入常规日志、插件上下文或客户端错误。
- 主密钥不得与数据库备份放在同一可读位置。密钥注入、轮换、恢复和缺失时的启动行为仍待确定。
- 管理 API 与 sidecar 内部 API 必须有鉴权、权限边界、速率限制和审计。
- 用户之间的会话、余额、usage、key 和管理操作严格隔离。
- session 数据默认 1 天保留；usage/billing/audit 保留期独立配置。
- 插件 capability 是 API 暴露控制，不替代进程级隔离、发布来源审查或签名校验。

## 9. 开放决策

实现和验收前仍需明确：

1. 性能目标：峰值并发流数、吞吐、P95/P99 TTFT、网关额外延迟、内存上限。
2. 预付余额预留规则：估算上限、余额不足时的拒绝点、供应商 usage 缺失时如何估算和结算。
3. 用户身份：登录标识、管理员角色、是否需要 MFA、邀请流程和凭据撤销。
4. 会话数据：用户删除/导出、备份保留、到期清理、加密与敏感内容策略。
5. 多协议矩阵：工具调用、多模态、JSON/reasoning 字段和供应商扩展首发支持列表。
6. WebSocket：具体客户端 wire protocol、上游协议矩阵、事件映射、未知事件处理及重连是否纳入首发。
7. 供应商重试：可重试错误类别、幂等判断、连接失败但上游可能已处理时的重复收费策略。
8. Drogon/Trantor 版本验证结果；若不满足背压/取消，是否批准额外上游客户端依赖。
9. 主密钥方案：系统密钥库/KMS、环境注入或受保护文件；轮换与恢复流程。
10. sidecar IPC：loopback HTTP、平台本机 socket/pipe 或持久任务表，以及服务启动依赖关系。
11. 插件发布信任：官方/自有插件白名单、签名/hash、配置授权与禁用审计。
12. 24 小时图表：指标种类、聚合粒度、时区、刷新延迟和历史范围。

## 10. 关键风险

- Drogon 默认 API 可能无法实现所需的增量上游读取、暂停和取消；这是阶段 0 的硬门槛。
- WebSocket 跨协议转换范围大，事件语义不对称；需先冻结 wire protocol 矩阵。
- 预付余额与流式 usage 结算涉及预留和实际费用差异，账务必须幂等并可审计。
- 会话持久化提升压缩能力，但扩大敏感数据存储面；1 天 TTL 不是完整隐私策略。
- 同进程原生插件可崩溃、死锁或访问宿主权限；capability 只能约束正常 API 使用。
- 三协议转换可能丢失供应商特有语义；需声明支持矩阵并验证工具调用/多模态边界。
