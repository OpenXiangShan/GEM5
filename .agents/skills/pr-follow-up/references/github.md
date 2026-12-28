# 用 gh 只读核对一轮反馈

以下示例从仓库根目录运行。把示例编号换成目标 PR，跨仓库时同时替换 owner 和 repo。
优先复用插件已取全的数据。只补缺失的部分，下列查询可分开执行。

```bash
owner=OpenXiangShan
repo=GEM5
number=1566
project="$owner/$repo"
gh pr view "$number" --repo "$project" \
  --json url,state,isDraft,baseRefName,baseRefOid,headRefName,headRefOid,reviewDecision,reviewRequests
gh api --paginate "repos/$project/issues/$number/comments?per_page=100" \
  --jq '.[] | [.html_url, .user.login, .created_at, .body]'
gh api --paginate "repos/$project/pulls/$number/reviews?per_page=100" \
  --jq '.[] | [.html_url, .user.login, .submitted_at, .commit_id, .state, .body]'
gh api --paginate "repos/$project/pulls/$number/comments?per_page=100" \
  --jq '.[] | [.id, .in_reply_to_id, .html_url, .user.login, .original_commit_id, .path, .body]'
```

用 GraphQL 分页取每个线程的状态和首条评论。将首条的 `databaseId` 与上面行内评论的
`id` 对应，用 `in_reply_to_id` 找全回复。这样不需要在每个线程内再做嵌套分页。
若 ID 缺失、对不上或权限不足，回查原链接或单独读取该线程。核对每页 head 一致。

```bash
gh api graphql --paginate --slurp -F owner="$owner" -F repo="$repo" -F number="$number" -f query='
query($owner:String!, $repo:String!, $number:Int!, $endCursor:String) {
  repository(owner:$owner, name:$repo) {
    pullRequest(number:$number) {
      headRefOid reviewDecision
      reviewThreads(first:50, after:$endCursor) {
        nodes {
          id isResolved isOutdated
          comments(first:1) { nodes { databaseId url } }
        }
        pageInfo { hasNextPage endCursor }
      }
    }
  }
}'
```

需要检查 owner 和 CI 时再取文件列表及运行。针对当前目标分支读取 CODEOWNERS，
包括重命名的路径变化。检查单个 run 时把 `run_id` 和 `attempt` 换成实际值。

```bash
gh api --paginate "repos/$project/pulls/$number/files?per_page=100" \
  --jq '.[] | [.status, .previous_filename, .filename]'
gh pr checks "$number" --repo "$project" --json name,state,link,workflow
gh run view "$run_id" --repo "$project" --attempt "$attempt" \
  --json event,headSha,attempt,conclusion,jobs,url
gh run view "$run_id" --repo "$project" --attempt "$attempt" --log-failed
```

`gh pr checks` 可能因失败或等待返回非零，也可能缺少按标签触发的历史运行。
按需从 PR 评论的运行链接或 Actions 补查。run 的 `headSha` 单独不能证明 checkout 的版本。
对照 checkout 日志、工作流的 ref 和实际报告的基线。重跑还要核对 attempt。

## 回放时容易漏掉的证据

- [#1478 顶层意见](https://github.com/OpenXiangShan/GEM5/pull/1478#issuecomment-7763908984)
  提出了 `vsetvl` 切换 SEW 后紧跟 `vfadd.vv` 的错误路径译码反例。
  [作者回复](https://github.com/OpenXiangShan/GEM5/pull/1478#issuecomment-7765642501)
  说明本地复现和修复。要确认最终结果，还需看目标版本返回路径及定向测试。
- [#1508 的重测说明](https://github.com/OpenXiangShan/GEM5/pull/1508#issuecomment-7797371998)
  指出原主线有问题。rebase 后要重新配对候选和基线，不能沿用旧跑分。
- [#1566](https://github.com/OpenXiangShan/GEM5/pull/1566/files) 同时改了前端和
  `src/cpu/o3/commit.cc`。后者要查后端规则，不能只看 PR 标题或前端批准数。
