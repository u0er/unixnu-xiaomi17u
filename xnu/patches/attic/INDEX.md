# attic 归档索引

归档件不参与 CI 打包（`xnu.yml` 只复制顶层 `*.patch` / `*.sh`），保留只为溯源与一键恢复。
恢复方式：`cp xnu/patches/attic/<文件> xnu/patches/<新文件名>` —— 号位若已被活件占用，必须换新号。
**attic 不是工作区**：生成器/拷贝步骤不得把 attic 当输出目录（`0636` 因此发生过覆写，见下）。

| 归档文件 | 原路径 / 原号 | 字节 | sha256（前 16） | 归档理由 | 恢复条件 |
|---|---|---:|---|---|---|
| `0585-hfs-truncate-guard.patch` | `0585-hfs-truncate-guard.patch`（同名，号位退役） | 8,478 | `3c553cfa92c05b95` | 与 `0586` 同 preimage `675615a`，main 已 revert（`6e7033bd`），0586 是栈顶；两者同上时 0586 在 `FileExtentMapping.c:165` 失败 | 仅在放弃 0586、回退到 `675615a` 基线时 |
| `0607-pandora-bt-aseg-ack-retry.patch` | `0593-pandora-bt-aseg-ack-retry.patch` → 0607 | 3,265 | `4c2169b61d31b1e7` | 旧 ack-retry 线（PR #49），与 probe 双向拒绝，接 0601 在 2010 失败 | 仅在复现 bt2061-ackretry 分支时 |
| `0633-pandora-bt-aseg-tail-resync.patch` | `0598-pandora-bt-aseg-tail-resync.patch` → 0633 | 8,761 | `8fa26e6b2b5e5508` | 与 `0595-resync` 互斥（替代实现）：`0633 → 0595` 与 `0595 → 0633` 均在 `@4219` 拒绝；`0633` 后像 `15f3d47` 接 `0601` 在 **`@2010`** 拒绝（旧记录把两处混写成 4219） | 仅在复现 bt2062-tailresync 分支时（替换 0595）；**号位 `0633` 永久退役，不得按号恢复** |
| `0634-pandora-bt-aseg-ack-wide.patch` | `0591-pandora-bt-aseg-ack-wide.patch` → `attic/0605` → 0634 | 7,971 | `e5e678904f5645d6` | 旧线（PR #49）；`0605` 被相机 DT2E 活件占用，归档号从 0605 迁到 0634（MERGE14） | 仅在复现 bt2061-ackwide 分支时 |
| `0635-camera-rxcfg-dt2c.patch` | `0592-camera-rxcfg-dt2c` → `attic/0606` → 0635 | 945 | `59c23f0a395fa9d1` | 与顶层 `0599` 逐字节同（PR #52 旧号记录）；`0606` 号位让给活件，归档号迁到 0635（MERGE14） | 无需恢复：内容等于 `0599` |
| `0636-pandora-bt-bid-ffff-reset-once.patch` | `0606-pandora-bt-bid-ffff-reset-once.patch` → 0636 | 13,332→14,885 | `62c8b3d4…`→`dc01770a…` | preimage 是 **0603 的 postimage**，依赖 `BT_PERI_MAP_A_OPEN_MS`（仅 0603 定义），在 0602 栈顶失败 @2046；且与相机 `0606` 同号（MERGE14）。**14:34–14:39 被 lane 侧生成/拷贝步骤覆写，字节不稳定**；原 `-once` 哈希仅存于 14:14 测量 | 已被 `0640`（replay）取代；仅在复现 `-once` 变体时 |
| `0637-camera-rxcfg-dt2f.patch` | `0606-camera-rxcfg-dt2f.patch` → 0637 | 1,095 | `9d638ea6e4cc644e` | 与 `0605(dt2e)` 同 preimage `b5f0715` 的兄弟 rung（DT 0x2F），二者互斥；顶层保留已验证的 0605（→`a66a1d4`）（MERGE14） | 若 DT 0x2E 未成，恢复为 `0606` 并移除 0605（须重新仲裁） |
| `0638-pandora-bt-aseg-immediate-019.patch` | `0603-pandora-bt-aseg-immediate-019.patch` → `attic/0603` → 0638 | 18,096 | `e70454409c2a51ae` | 与 `0602` 在 `pandora_bt.c:4684` 双向互斥；14:17 lane 把同字节件放回顶层形成两处同号，归档副本让号 0638；14:38 仲裁后顶层件按同哈希 `mv -f` 合并回本文件（不产生第二副本） | **禁止**与 `0602` 同栈；若走 0x19 线须重新仲裁并同时用 `0640` |
| `0640-pandora-bt-aseg-bid-ffff-reset-replay.patch` | `0606-…-bid-ffff-reset-replay.patch` → 0640 | 5,168 | `17a5105cd954c45b` | `0603` 线的 ffff 后继（`index 7ec01bb..2ac7e16`），在 0603 上干净 `2ac7e16d`、在 0602 上失败 @5419；仲裁：`0603/0606` 不得与 `0602` 混用（MERGE14） | 仅随 `0638` 成对恢复（移除 `0602`），且须重新仲裁 |

| `0641-pandora-bt-bid-ffff-reset-replay.patch` | `0640-pandora-bt-bid-ffff-reset-replay.patch`（顶层，14:40） → 0641 | 5,614 | `f243f9ab0ada2f0f` | **建在 0602 线**上（`index 37354f5..ae682bd`），在 `37354f54` 干净 → `ae682bd9`、在 `7ec01bb4` 失败；内容合规，但仲裁要求顶层回到 37，故暂归档 | lead 明确提升时：`cp` 回顶层为 **`0622`**（`0640` 已退役且被 `attic/0640` 占用，见 MERGE15）；与 `0620`/`0621` 三选一 |
| `0642-pandora-bt-map-a-bid-ffff-reset-once.patch` | `0640-pandora-bt-map-a-bid-ffff-reset-once.patch`（顶层，14:46） → 0642 | 4,434 | `a6638f49e73ceae1` | 建在 0602 线（`index 37354f5..8de9c89`），0602 上干净 → `8de9c89d`；**现被顶层 `0620` 取代**：两者代码逐行同，唯一差异是注释里的自身号 `0640`→`0620`（故 blob `8de9c89d`→`253607c3`） | 无需恢复：内容 == 顶层 `0620`（差异仅注释号） |
| `0643-nezha-island-16pm-geometry.patch` | `0595-nezha-island-16pm-geometry.patch`（顶层，17:11） → 0643 | 2,721 | `e6ce5845928c958f` | **号位**：`0595` 是 BT canonical 栈第 2 级（`0593 → 0595 → 0601 → 0602`），island 件让号；**形态**：CRLF 78 处、无 `diff --git`，导出基线也不是打包树（见 PATCH_MERGE15 §4） | 仅当按打包基线 `a0a90df`（0594 postimage）重导出 LF 版并过 `git apply` 后，由 lead 提升为 `0630–0632` 段活号 |
| `0649-pandora-qseed-override.patch` | `0649-pandora-qseed-override.patch`（顶层，19:45） → 0649（同名，号位退役） | 3,903 | `aafaeb1a0637ecab` | 与顶层 `0650` 改同一段 `SC_Q_OP_MODE`：`0648 → 0649 → 0650` 在 `@743` 拒绝，`0648 → 0650` 才落 `d26762c`；`0650` 是 img26h 实机验证的修复，`0649` 只是 boot-arg 试验件。按 NUMBERS §1.3 互斥只留一枚（PATCH_FIX18） | 仅当放弃 `0650` 的 XRGB 默认、改走 `pandora_qseed_off/pandora_qop` 运行时开关时；须同时删 `0650` 并重排 0654/0655 |
| `0566-sweetfb-rotate-copy.patch` | `0566-sweetfb-rotate-copy.patch`（顶层，PATCH_AUDIT21） → 0566（同名，号位退役） | 1,221 | `e2d94bcbe580b7fc` | 前像 `fd741f2` 不在打包链（`b7bbf39 → 0572 → …`）上：在真基线上 `git apply --check` rc=1，CI 一直静默跳过；已产出镜像（img26i/img26j 系）不含其 `pv >> 8` 改动。它不是 0572 的前像，属另一分支（`fd741f2 → 1eeafab`） | 仅当按 `b7bbf39` 重基、重算后像并通过 `NUMBERS.md §3` 全门禁后，由 lead 提升（不要直接 `cp` 回顶层） |
| `0605-camera-rxcfg-dt2e.patch` | `0605-camera-rxcfg-dt2e.patch`（顶层，PATCH_AUDIT21） → 0605（同名，号位退役） | 1,059 | `ccfb7a7c14e5b3bf` | 与 `0645` 同 preimage `b5f0715`（post-0604）；`0645+0651` 是 camera15/17 已 build（CI `45999259031`）并 boot（cam18 180 s）的链，终态 `95a63d7`；两者同栈会产出未验证组合 `d90f4ff`（0645 +6、0651 +6 offset） | 若改走 DT2E 阶梯：先移除 `0645/0651`，再重新仲裁（原 `attic/0637` 为 DT2F 兄弟件） |
| `0623-pandora-bt-drain-no-ack-0622b-a.patch` | `0623-pandora-bt-drain-no-ack-0622b-a.patch`（顶层，PATCH_AUDIT21） → 0623（同名，号位退役） | 3,344 | `beb9c88f15e964e7` | 与 `0624(B)` 同 preimage（post-0622），互叠任一方向 rc=1；`0625(C)` 建在 B 后像 `b8ebd488` 上（CI `46061555111` success），留 B 才有前向路径；A 的“ACK 解耦”结论已由 bt2067 单靴取证，不需要留在栈里 | 须把 `0625(C)` 重基到 A 后像 `4c313335` 并重新仲裁 |

- 全部归档件 `\r` = 0，**例外两枚**：`0636`（生成器覆写的历史版本，无 `diff --git`）与 `0643`（原始 CRLF+无头字节 `e6ce5845`，与 PR #68 的 blob `a19e030d` 逐字节一致；改写会让 island7 的 CI 记录失真）。attic 不参与 CI，故这两枚的 CRLF 不影响打包；**任何提升必须先转 LF 并补 `diff --git`**。
- `attic/0640-…superseded`（5,614 B，`f243f9ab`）在 MERGE15 删除：与 `0641` **逐字节同**，属 14:40 `mv -f` 合并后残留的第二副本；`0640` 号位仍由 0603 线 replay 持有，**不再作为 0641 的提升目标**。
- 顶层 `0602` 是唯一 BT 拒绝语义栈（仲裁 2026-11-27 14:38）；`0638`/`0640` 只作历史分支溯源，不参与打包。
- `attic/0603` 在 14:20 已让号到 `0638`；`0639` 已由 2026-11-29 LANE_PATCH5 用于 0676 latch（归档段自此满）；`0641` 在 14:46 被同哈希重发件刷新（`mv -f`，字节未变）。
- **2026-11-28 PATCH_FIX18**：活件让号不入 attic，只在此留查号记录 —— `0648a` → 顶层 `0655`，`0651-pandora-qseed-rot-probe` → 顶层 `0654`；vidc lane 私有件 `.temp/opt-vidc19/0633-pandora-vidc-qhdr-pack-and-diag.patch` 未进 attic，直接提升为顶层 `0656`（`index 7f4201b..098946b`）。因此 `0633` 号位仍只由本目录 BT 件占用，且永久退役。
- 本目录现 17 枚 `*.patch`（12 + `0649` + `0566/0605/0623` + `0639`）。行尾例外仍是 `0636`（生成器覆写历史）与 `0643`（原始 CRLF/无头），其余 15 枚 `\r` = 0。attic 不参与 CI，故例外不影响打包；任何提升仍须先过 `NUMBERS.md` §2/§3。
- **2026-11-28 PATCH_AUDIT21**：`0566/0605/0623` 三枚按 `NUMBERS.md §1.3` 归档（前两枚由 §3 的 index 链实测判定离链/同前像，第三枚为 A/B 互斥仲裁）。三枚字节未改，sha256 与归档前相同；顶层由 53 降为 50，捆包链 50/50 正向 + 50/50 反向。

## 2026-11-29 LANE_PATCH5：0676 二选一归档

| 归档文件 | 原路径 / 原号 | 字节 | sha256（前 16） | 归档理由 | 恢复条件 |
|---|---|---:|---|---|---|
| `0639-sweetusb-ncm-tx-latch.patch` | `0676-sweetusb-ncm-tx-latch.patch`（顶层）→ 0639 | 6,160 | `c14513dcb1d3f1ee` | 与顶层 `0676-sweetusb-dwc3-txfifo.patch` 同 preimage `5957666`、同 hunk 区双向互斥（dwc3→latch `sweet_usb.c:223` 拒，latch→dwc3 `:983` 拒）；dwc3 已在镜像 `970f7716` 单靴取证（0x84 = 255 NTB / 171,452 B、无 FIFO4 回退），latch 无 boot/CI 且缺 `diff --git`/`index`（过不了 `NUMBERS.md §3` 首门）。按 §1.3 只留 dwc3。 | 仅当放弃 dwc3、或按 dwc3 后像 `fd5955b` 重做为独立后继（新活号，建议 0678 起）并通过实机 D4/RX 再武装判据；不得按 0676 号位直接恢复。 |
| `0730-iokit-unstub-get-properties.patch` | `0730-…`（同名；2026-12-06 06:22 半途插入顶层，未入 CHAIN/SPINE/workflow pin，伴随 .temp/0730-gen.patch；preflight P1/P2 必 FAIL） | 903 | `1ba9a5025d877786` | lead 2026-12-06：为 USB 0721/0722/0723 原子 change-set 清除唯一未验证变量；该件为 IOUserClient::registryEntryGetProperties unstub，owner lane 的独立 change-set 未完成 | owner lane 完成完整 change-set（CHAIN/SPINE/workflow pins + preflight 全 PASS + CI）后按新号恢复 |
