# AtomGit 发布与「最新版本」标记

> 适用对象：维护者。本文说明 AtomGit 镜像仓库的「最新版本」徽标为什么可能指错版本，以及每次发版时应如何正确设置。

## 现象

AtomGit 仓库的 Releases 列表与发行版页面上，`v1.0.0` 一直带有绿色「最新版本」徽标，而实际最新版本已经推进到 `v2.1.1`。

## 原因

AtomGit 的 Release 有一个独立于 tag 和发布时间的字段 `release_status`，取值只有两种：

| 取值 | 含义 |
|---|---|
| `pre` | 预发布版本 |
| `latest` | 最新版本 |
| `none`（或省略） | 普通版本，不带任何徽标 |

这个字段**不会**根据发布时间或语义化版本号自动滚动。首个 Release 创建时平台会默认写入 `latest`，之后新建的 Release 如果请求体里不带 `release_status`，就都落成 `none`，徽标于是永远停在那第一个版本上。

当前 46 个 Release 的实际状态可以直接验证：

```bash
curl -s "https://api.atomgit.com/api/v5/repos/gcw_dkdsv0bD/Octans/releases?per_page=100" \
  | python -c "import json,sys; [print(r['tag_name'], r['release_status']) for r in json.load(sys.stdin)]"
```

输出中只有 `v1.0.0` 是 `latest`，`v1.1.0` 至 `v2.1.1` 全部为 `none`。

注意 `releases/latest` 接口返回的确实是 `v2.1.1`——它按发布时间取最新的一条，与 `release_status` 无关。所以页面徽标和 `latest` 接口不一致是预期行为，不是缓存问题。

## 修复

用「更新仓库 Release」接口把 `latest` 从旧版本搬到当前版本。这一步必须在 AtomGit 上做，GitHub 仓库里没有任何文件能影响它。

需要先在 AtomGit 生成个人访问令牌（账号设置 → 访问令牌，勾选仓库读写权限），然后：

```powershell
# 1. 从旧版本摘掉 latest（置为空字符串）
curl.exe -X PATCH "https://api.atomgit.com/api/v5/repos/gcw_dkdsv0bD/Octans/releases/v1.0.0?access_token=<TOKEN>" `
  -H "Content-Type: application/json" `
  -d '{\"name\":\"v1.0.0\",\"body\":\"<原描述>\",\"release_status\":\"\"}'

# 2. 给当前版本打上 latest
curl.exe -X PATCH "https://api.atomgit.com/api/v5/repos/gcw_dkdsv0bD/Octans/releases/v2.1.1?access_token=<TOKEN>" `
  -H "Content-Type: application/json" `
  -d '{\"name\":\"v2.1.1\",\"body\":\"<原描述>\",\"release_status\":\"latest\"}'
```

`PATCH` 接口的 `name` 和 `body` 是必填字段，改动 `release_status` 时必须把原有的名称和描述一起回传，否则会被覆盖成空。

仓库内已附带脚本 `scripts/atomgit-set-latest.ps1`，自动读取旧标记、搬运描述、校验结果，避免手工复制 body：

```powershell
$env:ATOMGIT_TOKEN = "<你的令牌>"
pwsh ./scripts/atomgit-set-latest.ps1 -Tag v2.1.1
```

## 后续发版约定

- 每次在 AtomGit 创建 Release 时，请求体里显式带上 `"release_status": "latest"`；上一版本同步改成 `""`。
- 预发布（如 `v2.2.0-rc1`）用 `"release_status": "pre"`，不要占用 `latest`。
- GitHub 侧的「Latest」由 GitHub 自己按发布时间判定，无需干预；两边的徽标互不影响。
