## Release Note

### 2027.1.1 Version 2.6.33
- fix: 同步上传在复用空闲断开连接（注册 `CURLOPT_SEEKFUNCTION`）及外层重试（清理 `eofbit/failbit`）时精确回卷可定位输入流至初始偏移并同步重置流式 CRC64 与发送计数；对 `appendObject`、`modifyObject` 等非幂等请求显式禁用自动回卷。
- feat: 补充上传流断连回卷恢复、回卷失败、外层重试及读取提前结束中止的结构化窗口限频与脱敏诊断日志。

### 2026.12.28 Version 2.6.32
- fix: `CompleteMultipartUpload` 外层重试时重放请求体流，避免重试发送空正文导致服务端解析失败。
- fix: 断点拷贝保留源对象元数据与历史 checkpoint 路径格式兼容性；上传分片 checkpoint 头文件显式包含定宽整数类型以兼容高版本编译器。
- feat: 同步 HTTP 耗时诊断日志补充本地源端口信息。

### 2026.10.29 Version 2.6.31
- fix: TosResponse 显式包含定宽整数头文件，避免 GCC 15 标准库减少间接头文件引用后编译失败。
- fix: CMake 构建策略兼容 CMake 4，保留原最低版本要求，并兼容测试依赖 GoogleTest 1.8.1 的旧策略声明。
- fix: 同步上传、下载和断点拷贝完整保留原始 TosError；并发分片失败返回首个错误，避免被通用失败、取消或清理错误覆盖；补齐连接失败和超时的诊断字段；非 JSON 错误正文保留原文，并从响应头补齐缺失的 RequestId。
- fix: endpoint 校验拒绝请求时提供空响应诊断对象，避免上层错误处理解引用空指针。
- fix: 错误 JSON 解析忽略类型不合法的字段并保留有效字段；同步上传、下载和断点拷贝捕获工作线程异常，避免异常逃出线程导致进程终止。
- fix: 同步上传校验输入流读取长度及计数边界，捕获读取和进度回调异常，避免非法长度进入 CRC64 导致崩溃；已知长度的流提前结束时中止请求。

### 2026.8.26 Version 2.6.30
- fix: UploadFileV2 保留 CompleteMultipartUpload 的原始错误，并支持按请求选择在 NoSuchUpload 时清理失效 checkpoint，同时补充 uploadId 可能已在远端完成合并、终止或过期的诊断信息

### 2026.8.13 Version 2.6.29
- fix: 当 sslCtxCallback 接管证书校验且未配置 caFile/caPath 时，同时关闭 libcurl 主机名校验，避免 callback 通过后仍因 curl 默认校验返回 curlCode 60

### 2026.7.6 Version 2.6.28
- fix: 修复 UploadFileCheckpointV2 损坏或截断 checkpoint 文件导致 JSON 解析异常并触发进程 abort 的问题
- fix: UploadFileCheckpointV2 checkpoint 写入改为临时文件原子替换，降低取消或异常退出时生成不完整 checkpoint 的风险

### 2026.6.26 Version 2.6.27
- fix: 当 sslCtxCallback 接管证书校验且未配置 caFile/caPath 时，避免 libcurl 默认 CA 校验继续返回 curlCode 60
- fix: 自定义 RequestHeader 按设计忽略 Connection 等禁止透传头域

### 2026.6.1 Version 2.6.26
- feat: 支持异步 SDK 源码引入及可选编译
- feat: 异步文件传输支持 posix、mmap、io_uring backend
- test: 补充异步接口、io_uring pause/resume、CRC64 端到端覆盖

### 2026.5.8 Version 2.6.24
- fix: 修复 MyRateLimiter Acquire 失败时未更新 lastTokenGiven_ 导致流控不准的问题
- fix: 修复 downloadPartConcurrent 中线程创建失败、getContent 为空等场景可能导致 core dump 的问题

### 2026.4.17 Version 2.6.23
- feat: 支持通过外部动态库注入 SSL_CTX callback，用于扩展 TLS 证书校验逻辑
- refactor: 优化 Linux example 中 external_ssl_callback 场景分发，并补充 SSL_CTX 观测示例

### 2026.4.16 Version 2.6.22
- feat: GetObject 接口新增支持传入外部 iostream 作为下载目标流
- feat: 增加 PutSymlink/GetSymlink 示例和相关能力
- fix: 若干 GetObject/CRC64 及 Symlink 相关细节问题修复

### 2026.3.30 Version 2.6.21
- createPart 在关闭自动识别 content-type 时默认使用 binary 类型
- 修复 HNS 桶 getFileStatus 接口缺失 etag 问题

### 2026.2.28 Version 2.6.20
- 支持选定源网卡或ip
- 优化编译

### 2025.8.23 Version 2.6.19
- 修复part size与文件长度能整除情况下无法上传的问题

### 2025.8.23 Version 2.6.18
- GetObjectToFile 接口稳定性加固

### 2025.8.4 Version 2.6.17
- 支持 deleteObject 接口携带 if-match 
- 支持事件通知回调

### 2025.6.23 Version 2.6.16
- 支持 请求指定请求头域

### 2025.4.19 Version 2.6.15
- 支持 请求时携带客户端证书
- 修复 默认流控实现中返回时间单位错误问题
- 支持 指定客户端签名时间
- 支持 递归删除目录和 Rename 递归创建目录

### 2025.1.23 Version 2.6.14
- 支持 Qos Policy 相关接口
- 支持 DeleteObject 和 DeleteMultiObjects 接口携带递归删除参数

### 2025.1.9 Version 2.6.13
- 修复：GetFileStatus 接口扁平桶返回对象名错误的问题

### 2024.7.24 Version 2.6.12
- 优化编译

### 2024.6.18 Version 2.6.11
- 支持分层命名空间桶
- 支持 User-Agent 扩展规范

### 2024.4.16 Version 2.6.10

- 修复：Windows 场景中，大对象 stat 系统调用兼容性

### 2024.3.28 Version 2.6.9

- 新增：初始化参数新增 ecs 和 env 的方式

### 2024.3.18 Version 2.6.8

- 修复：高时延日志参数单位
- 修复：DownLoadFile 为 0 场景可能 Core 的问题
- 修复：Windows 场景中，大对象返回 ContentLength 可能导致 Core 的问题
- 优化：初始化 Client，必选参数 Region 为空场景

### 2023.3.12 Version 2.6.7

- 修复：PreSignURL Query X-Tos-Credential 被重复编码问题

### 2023.3.11 Version 2.6.6

- 修复：DownLoadFile 并发场景写入文件有误
- 修复：DNS Cache 高并发场景可能导致 Core 的问题

### 2023.11.28 Version 2.6.5

- 新增：初始化的 Region 新增柔佛 ap-southeast-1
- 新增：支持配置打印高延迟日志
- 新增：异常信息中新增 EC 详细错误码
- 改变：重试策略适配服务端 Retry-After 机制
- 修复：预签名 URL 使用 AlternativeEndpoint 参数和预期行为不一致的问题

### 2023.11.21 Version 2.6.4

- 修复：windows 指定 unicode 时编码问题

### 2023.10.30 Version 2.6.3

- 修复：query 未进行 uri 编码的问题

### 2023.9.19 Version 2.6.2

- 新增：配置中新增 caPath 和 caFile 用于传递证书路径，方便 Windows 系统通过路径传递证书
- 新增：错误处理中新增 CurlErrCode 透传 libcurl 错误码
- 修复：少量 Windows 下编译报错

### 2023.8.9 Version 2.6.1

- 修复：Windows 编译动态库时的编译脚本错误

### 2023.7.10 Version 2.6.0

- 新增：支持单连接限速
- 新增：StorageClass 支持智能分层类型、冷归档
- 新增：CompleteMultipartUpload 接口支持 completeAll
- 新增：GetObject 支持设置图片转码参数
- 新增：支持使用自定义域名，初始化参数新增 isCustomDomain
- 新增：支持上传回调参数
- 新增：支持镜像回源参数增强
- 新增：支持重命名单个对象
- 新增：支持取回冷归档对象
- 新增：事件通知增加 MQ 类型

### 2023.7.4 Version 2.5.9

- 修复：增加针对 LibCurl 几种错误码的重试

### 2023.6.30 Version 2.5.8

- 修复：HTTP 客户端多线程中析构多次调用

### 2023.6.17 Version 2.5.7

- 新增：Windows 系统兼容性
- 修复：自定义元数据中文编码问题
- 修复：网络等错误时，客户端报错描述

### 2023.3.12 Version 2.5.6

- 修改：放开参数校验限制

### 2023.3.10 Version 2.5.5

- 修复：删除多余的文件

### 2023.3.5 Version 2.5.4

- 新增：连接池实现
- 修复：重试机制

### 2023.3.2 Version 2.5.3

- 修复：优化可移植性

### 2023.2.23 Version 2.5.2

- 修复：当前对对象本身没有 crc64 的场景，Crc64 会校验不通过

### 2023.2.23 Version 2.5.1

- 修复：ListObjectsType2 将会默认返回owner信息
- 修复：修复 ListMultipartUploads,ListParts,deleteMultiObjects,listUploadedParts 解 Json 的强校验
- 修复：对 Header 中参数进行格式转换时，会判断是否有该 Header，而不是现有的直接转换逻辑
- 修复：uploadFile 和 resumableCopyObject 在调用 cancel isAbortFunc 时，没有正确清理 checkpoint 文件

### 2022.11.16 Version 2.5.0

- 新增：桶跨区域复制相关接口
- 新增：桶多版本相关接口
- 新增：桶配置静态网站相关接口
- 新增：桶事件通知相关接口
- 新增：自定义域名相关接口
- 新增：断点续传复制接口
- 新增：目录分享签名接口
- 修复：uploadFile不支持空文件

### 2022.11.16 Version 2.4.2

- 修复: ClientV2 增加对 ClientV1 接口兼容性

### 2022.11.10 Version 2.4.1

- 修复: GCC 4.8.5 兼容性问题

### 2022.10.31 Version 2.4.0

- 新增：客户端 DNS 缓存功能
- 新增：Proxy 功能
- 新增：ListObjectsType2 接口
- 新增：桶生命周期相关接口
- 新增：桶策略相关接口
- 新增：桶存储类型相关接口
- 新增：桶 CORS 相关接口
- 新增：桶镜像回源相关接口
- 新增：桶 ACL 相关接口
- 新增：对象标签相关接口
- 新增：fetch 相关接口
- 修改：统一错误定义
- 修复：下载文件缺陷

### 2022.10.7 Version 2.2.0

- 新增：ClientV2
- 新增：断点续传 DownloadFile 接口
- 新增：上传/下载可支持进度条
- 新增：客户端断流校验功能
- 新增：上传/下载客户端限速功能
- 新增：客户端 CRC 校验功能
- 新增：引入请求重试

### 2022.5.30 Version 0.2.1

- 支持 federation token

### 2022.5.9 Version 0.2.0

- 修复预签名 url 中的符号函数

### 2022.4.9 Version 0.1.1

- 修复 signer 中的并发错误
- 删除头中的 json 依赖项

### 2022.4.1 Version 0.1.0

- 第一版 C++ SDK
