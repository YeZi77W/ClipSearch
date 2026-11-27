# Distributed Media Storage

基于 C++17 的 Linux 分布式媒体文件存储项目，提供文件上传、寻址、下载和删除，以及断点续传。Tracker 控制面使用自研 HighPerfRPC；文件数据通过 Storage 服务传输。项目适合作为媒体文件的数据入口，不包含转码、切片或完整流媒体分发功能。

ClipSearch 使用该存储系统读写视频原片，提供浏览器上传、播放、中文文字搜索和图片搜索。已有 Ubuntu 环境可直接参考 [ClipSearch 启动与演示](#clipsearch-启动与演示)。

## 架构与能力

- Tracker：维护节点状态，将用户路由到存储组；MySQL 保存路由，Redis 提供缓存。
- ID Server：通过 MySQL 事务分配路径号段，支持多个实例。
- Storage：同组节点共享挂载卷和元数据库，支持故障切换、上传会话、文件发布与删除恢复。
- Client：支持分块上传、断点续传、范围读取、下载校验及删除。
- `src/06_http` 保留旧版存储 HTTP 实现，当前 CMake 未构建该模块。ClipSearch 的 HTTP 接口由 Drogon 提供。

同组共享卷是共同依赖，项目不负责副本复制；示例演示为单机多进程，并非多机容灾证明。配置、数据库、协议和部分程序保留历史 `tnv` 标识，以兼容现有实现。

## 依赖与构建

需要 Linux、CMake 3.20+、C++17 编译器、ACL C/C++ (`libacl_all`)、MySQL/MariaDB 客户端开发库、OpenSSL、匹配版本的 Protobuf 编译器与完整开发库。运行演示还需 MySQL、Redis、Python 3 和 `mountpoint`。HighPerfRPC 源码包含在 `third_party/HighPerfRPC` 中。

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DACL_ROOT=/path/to/acl
cmake --build build -j4
```

ACL 已安装到系统路径时可省略 `ACL_ROOT`；也可指定 `ACL_CPP_INCLUDE_DIR`、`ACL_INCLUDE_DIR` 和 `ACL_LIBRARY`。构建生成 `build/bin/{tracker,id,storage,client,tnv_bench,tnv_file_bench}`。需要替换 RPC 源码时可设置 `HIGHPERFRPC_SOURCE_DIR`。

## 独立存储演示

以下使用隔离的测试环境。先准备 MySQL、Redis 和一个可写的共享挂载点；示例脚本要求 `/mnt/tnv/group001` 已挂载。复制 `etc/demo/*.cfg` 到项目外，填写测试数据库账号及密码。`sql/demo.sql` 创建三个演示数据库，不覆盖已有库；需事先创建账号并授予对应权限。`sql/id.sql`、`tracker.sql` 和 `storage.sql` 含 DROP DATABASE，执行前务必确认目标。

```bash
export PROJECT="$PWD"
export BUILD="$PROJECT/build"
mkdir -p "$HOME/media-demo/config" "$HOME/media-demo/run"
cp "$PROJECT"/etc/demo/*.cfg "$HOME/media-demo/config/"
# 编辑配置中的数据库凭据，然后在隔离环境中初始化
mysql -u root -p < "$PROJECT/sql/demo.sql"
# 按实际环境准备并挂载 /mnt/tnv/group001
bash "$PROJECT/scripts/start_demo.sh" --build "$BUILD" --config-dir "$HOME/media-demo/config" --run-dir "$HOME/media-demo/run"
python3 "$PROJECT/scripts/smoke_client.py" --client "$BUILD/bin/client"
bash "$PROJECT/scripts/stop_demo.sh" --run-dir "$HOME/media-demo/run"
```

演示服务使用 Tracker 21010、ID 22000、Storage 23000/23001；日志位于 run 目录。客户端用法可通过不带参数运行 `build/bin/client` 查看。测试环境中的凭据、数据库和业务文件不要提交至 GitHub。

## ClipSearch 启动与演示

### 已配置的 Ubuntu 环境

先确认 MySQL、Redis 和存储服务可用。存储已经运行时，直接启动 AI 和业务服务。已停止存储时，用原配置和运行目录重新启动。

```bash
CS_RUN="$HOME/clipsearch-stage1"
CS_PROJECT=$(cat "$CS_RUN/stage3-source-path")
CS_STORAGE_BUILD="$CS_RUN/build-base"
if [ ! -x "$CS_STORAGE_BUILD/bin/storage" ]; then
  CS_STORAGE_BUILD="$CS_RUN/build-stage3"
fi
mountpoint /mnt/tnv/group001 &&
bash "$CS_PROJECT/scripts/start_demo.sh" --build "$CS_STORAGE_BUILD" \
  --config-dir "$HOME/tnv-demo/config" --run-dir "$CS_RUN/storage-run"
```

**AI 终端**。保留原 AI 数据目录，模型缓存和已分析视频在重启后可以继续使用。

```bash
CS_RUN="$HOME/clipsearch-stage1"
CS_PROJECT=$(cat "$CS_RUN/stage3-source-path")
export CLIPSEARCH_AI_TOKEN="$(cat "$CS_RUN/ai-token")"
export CLIPSEARCH_AI_DEVICE=cpu CLIPSEARCH_AI_DATA_DIR="$CS_RUN/ai-data" HF_HUB_OFFLINE=1
cd "$CS_PROJECT/ai_service" &&
  "$CS_RUN/ai-venv/bin/python" -m uvicorn app:app --host 127.0.0.1 --port 8091 --workers 1
```

**业务终端**。等 AI 终端显示 `Application startup complete` 后执行。

```bash
CS_RUN="$HOME/clipsearch-stage1"
CS_PROJECT=$(cat "$CS_RUN/stage3-source-path")
export CLIPSEARCH_AI_TOKEN="$(cat "$CS_RUN/ai-token")"
curl -fsS http://127.0.0.1:8091/health &&
  "$CS_RUN/build-stage3/bin/clipsearch_server" \
    --config "$CS_RUN/clipsearch-stage2.json" --web-root "$CS_PROJECT/web/dist"
```

**浏览器演示**。在 Ubuntu 打开 [ClipSearch](http://127.0.0.1:8080/)，上传 `red-blue.mp4`，等视频显示「已完成」并生成封面。搜索「蓝色背景」，点击 6 秒的结果查看蓝色画面。选择 `blue.png` 查询可再次定位到 6 秒。搜索「红色背景」可跳回同一视频前段。上传 `green.mp4` 后，可搜索「绿色背景」演示跨视频切换。已有样片可直接使用，缺少时在另一个 Ubuntu 终端生成。

```bash
CS_FIXTURES="$HOME/clipsearch-stage1/stage3-fixtures"
mkdir -p "$CS_FIXTURES"
ffmpeg -n -f lavfi -i 'color=c=red:s=320x240:r=25:d=6' \
  -f lavfi -i 'color=c=blue:s=320x240:r=25:d=4' \
  -filter_complex '[0:v][1:v]concat=n=2:v=1:a=0[v]' -map '[v]' \
  -c:v libx264 -pix_fmt yuv420p -movflags +faststart "$CS_FIXTURES/red-blue.mp4"
ffmpeg -n -f lavfi -i 'color=c=green:s=320x240:r=25:d=3' \
  -c:v libx264 -pix_fmt yuv420p -movflags +faststart "$CS_FIXTURES/green.mp4"
ffmpeg -n -ss 6 -i "$CS_FIXTURES/red-blue.mp4" -frames:v 1 "$CS_FIXTURES/blue.png"
```

停止时先在业务、AI 终端分别按 `Ctrl+C`。需要停止存储时，用启动它时的运行目录执行 [stop_demo.sh](scripts/stop_demo.sh)。

### 从空环境安装

准备上文的存储依赖，以及 Drogon 1.9.14、FFmpeg/ffprobe、Python 3.12 与 venv、Node.js（20.x 的 20.19+ 或 22.x 的 22.12+）和 npm。ACL、Drogon 安装在用户目录时，CMake 需要对应路径。缺少 Drogon 时可在 Ubuntu 按下列方式安装到用户目录。

```bash
CS_RUN="$HOME/clipsearch-stage1"
sudo apt install git libjsoncpp-dev uuid-dev zlib1g-dev libssl-dev ffmpeg python3.12-venv
mkdir -p "$CS_RUN"
git clone --branch v1.9.14 --depth 1 --recurse-submodules --shallow-submodules \
  https://github.com/drogonframework/drogon.git "$CS_RUN/drogon-src"
cmake -S "$CS_RUN/drogon-src" -B "$CS_RUN/drogon-build" \
  -DCMAKE_BUILD_TYPE=Release "-DCMAKE_INSTALL_PREFIX=$CS_RUN/drogon-install" \
  -DBUILD_CTL=OFF -DBUILD_EXAMPLES=OFF -DBUILD_ORM=OFF \
  -DBUILD_BROTLI=OFF -DBUILD_YAML_CONFIG=OFF -DBUILD_TESTING=OFF
cmake --build "$CS_RUN/drogon-build" -j4
cmake --install "$CS_RUN/drogon-build"
```

把源码放在 Ubuntu 本地文件系统，再进入源码目录。通过 VMware 共享目录同步时，可排除 `_models`、`_wheels`、`web/node_modules`、`web/dist` 和 Python 缓存，按需从共享目录读取安装备份。

```bash
CS_PROJECT="$PWD"
CS_RUN="$HOME/clipsearch-stage1"
mkdir -p "$CS_RUN"/{uploads,ai-scratch,storage-run} "$HOME/tnv-demo/config"
cmake -S "$CS_PROJECT" -B "$CS_RUN/build-stage3" \
  -DCMAKE_BUILD_TYPE=Release -DTNV_BUILD_CLIPSEARCH=ON \
  "-DACL_LIBRARY=$HOME/acl/libacl_all.a" \
  "-DCMAKE_PREFIX_PATH=$CS_RUN/drogon-install" &&
cmake --build "$CS_RUN/build-stage3" -j4 &&
(cd "$CS_PROJECT/web" && npm ci && npm run build) &&
printf '%s\n' "$CS_PROJECT" > "$CS_RUN/stage3-source-path"
```

ACL 或 Drogon 使用系统安装时，省略对应的路径参数。参照 [独立存储演示](#独立存储演示) 初始化存储库和挂载卷，把 demo 配置复制到 `$HOME/tnv-demo/config`，填好数据库凭据。使用上节命令启动存储服务即可。ClipSearch 构建已包含底层服务。

用管理员账号创建业务库。若库中已有 `analysis_status` 列，下面的命令会跳过迁移。复制 [业务配置示例](etc/clipsearch.stage2.example.json) 后填好业务库凭据、上传目录和分析临时目录的绝对路径。业务账号需要库的读写权限。

```bash
mysql -u root -p < "$CS_PROJECT/sql/clipsearch.sql" &&
CS_COLUMN=$(mysql -u root -p -NBe "SHOW COLUMNS FROM clipsearch.videos LIKE 'analysis_status';") &&
{ test -n "$CS_COLUMN" || mysql -u root -p < "$CS_PROJECT/sql/clipsearch_analysis_migration.sql"; } &&
cp --no-clobber "$CS_PROJECT/etc/clipsearch.stage2.example.json" "$CS_RUN/clipsearch-stage2.json"
nano "$CS_RUN/clipsearch-stage2.json"
if [ ! -f "$CS_RUN/ai-token" ]; then
  (umask 077; openssl rand -hex 32 > "$CS_RUN/ai-token")
fi

python3.12 -m venv "$CS_RUN/ai-venv"
AI_PY="$CS_RUN/ai-venv/bin/python"
"$AI_PY" -m pip install torch==2.10.0 torchvision==0.25.0 \
  --index-url https://download.pytorch.org/whl/cpu
"$AI_PY" -m pip install -r "$CS_PROJECT/ai_service/requirements.txt"
```

首次联网加载模型时，从上节的 AI 启动命令中去掉 `HF_HUB_OFFLINE=1` 并确保当前终端未设置该变量。之后离线运行即可。已有 Windows 离线备份时，可直接把 `_models` 下的四个文件复制到固定修订的缓存目录，再按上节命令离线启动。

```bash
CS_MODELS="$CS_RUN/ai-data/models/models--OFA-Sys--chinese-clip-vit-base-patch16/snapshots/36e679e65c2a2fead755ae21162091293ad37834"
mkdir -p "$CS_MODELS"
cp --no-clobber /mnt/hgfs/clipsearch-src/_models/{config.json,preprocessor_config.json,pytorch_model.bin,vocab.txt} \
  "$CS_MODELS/"
```

`_wheels` 是 Ubuntu x86_64 / Python 3.12 安装备份，含 CPU 版 PyTorch、torchvision、FAISS 和 NumPy。安装时可用 pip 的 `--find-links /mnt/hgfs/clipsearch-src/_wheels` 复用这些文件，其余依赖仍需安装。

### 实现与验收

- [Drogon 业务服务](src/clipsearch)经现有 SDK 发布和读取 MP4，使用 HTTP Range 支持拖动播放。MySQL 保存业务元数据和分析状态。默认上传上限为 32 MiB。
- 后台分析线程下载原片，再交给 [FastAPI](ai_service/app.py)。FFmpeg 每 3 秒抽帧，Chinese-CLIP 生成 512 维单位向量。AI 端持久化 JPEG、帧清单和向量，重启时重建 FAISS 索引。AI 数据目录由一个服务进程独占。
- 文字和 JPEG/PNG 查询共用 FAISS 精确 Top-K。C++ 提供可见且已完成的视频 ID，AI 端在排序前应用候选过滤。业务端返回前复查视频状态。删除先隐藏业务记录，AI 端持久化撤销标记，防止在途分析重新发布。
- Ubuntu CPU 实机验收通过，覆盖上传、Range 播放、抽帧和封面、文字和图片搜索、同视频及跨视频跳转、删除后搜索和缩略图失效。AI 停止时两种搜索返回 `503`，已有视频可播放。AI 重启后恢复搜索，分析回归测试通过。
- [视频管理与 Range](tests/clipsearch_stage1.py)在未启用 AI 的配置下验证。[分析与封面](tests/clipsearch_stage2.py)及[索引产物检查](tests/clipsearch_artifact_check.py)用于检查后台分析。[文字和图片搜索](tests/clipsearch_stage3.py)可验证正常搜索、AI 停止和重启后检索。使用各脚本的 `--help` 查看参数。

对已启动的服务复跑搜索验收。脚本默认清理由本次测试上传的样片。用于重启验证时，可附加 `--keep` 保留第二个样片。

```bash
CS_RUN="$HOME/clipsearch-stage1"
CS_PROJECT=$(cat "$CS_RUN/stage3-source-path")
CS_FIXTURES="$CS_RUN/stage3-fixtures"
"$CS_RUN/ai-venv/bin/python" "$CS_PROJECT/tests/clipsearch_stage3.py" \
  --base-url http://127.0.0.1:8080 \
  --input "$CS_FIXTURES/red-blue.mp4" --other "$CS_FIXTURES/green.mp4" \
  --query '蓝色背景' --query-image "$CS_FIXTURES/blue.png" --target-ms 6000
```

## 目录与测试

| 目录 | 用途 |
| --- | --- |
| `src/`、`proto/` | C++ 存储、SDK、ClipSearch 业务及控制面协议 |
| `ai_service/`、`web/` | Python 分析与检索服务、Vue 页面 |
| `etc/`、`sql/` | 配置示例、建库和迁移脚本 |
| `scripts/`、`tests/` | 启动、采集和回归验收 |
| `third_party/HighPerfRPC/` | 构建所需的 RPC 框架源码 |

底层设计详见 [项目设计说明](项目设计说明.md)，集成测试入口见 [测试说明](tests/README.md)。安装 AI Python 依赖后，可运行 `python3 -m unittest discover -s tests -p 'test_*.py'` 执行单元测试。
