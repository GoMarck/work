# 2026 年 12 月工作记录

☑ 已完成 · ☐ 未完成 · ☒ 失败

## yuanrong-datasystem

| 工作事项 | 状态 | 最近进展（北京时间） | PR |
| --- | :---: | --- | --- |
| HiXL D2RH 支持元数据亲和路由和传输指标 | ☑ | 12-03 19:03 合入 openEuler `master`。 | [PR#2747](https://gitcode.com/openeuler/yuanrong-datasystem/merge_requests/2747) |
| 集群管理切换至 Coordinator，移除 etcd 和 gRPC 依赖 | ☐ | 12-04 仍在评审。 | [PR#2741](https://gitcode.com/openeuler/yuanrong-datasystem/merge_requests/2741) |
| 设计 TransferEngine | ☐ | 12-04 列为设计事项。 | — |

## xLLM

| 工作事项 | 状态 | 最近进展（北京时间） | PR |
| --- | :---: | --- | --- |
| 接入 Yuanrong DataSystem 作为可选的 Host KV Cache 后端 | ☐ | 11-26 提交，截至 12-04 仍为草稿。 | [PR#2840](https://github.com/xLLM-AI/xllm/pull/2840) |
| 将 Host KV Cache 写回移至独立线程 | ☐ | 11-26 提交，截至 12-04 仍待合入。 | [PR#2855](https://github.com/xLLM-AI/xllm/pull/2855) |

## vLLM-Ascend

| 工作事项 | 状态 | 最近进展（北京时间） | PR |
| --- | :---: | --- | --- |
| 修复 RFork 无法传输含存储间隙的 MLA 投影权重的问题 | ☑ | 12-03 通过昇腾 NPU 验证，21:29 合入上游 `main`。 | [PR#24311](https://github.com/vllm-project/vllm-ascend/pull/24311) |
