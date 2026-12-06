# 补丁编号与打包规则（自 PATCH_MERGE14 · 2026-11-27 起）

> 本文件不参与 CI：`xnu.yml` 只 `cp xnu/patches/*.patch xnu/patches/*.sh dxb/patches/`，
> 顶层 `*.patch` 是唯一的"活"命名空间，`attic/`、`*.md` 天然被排除。

## 1. 编号规则

1. **唯一**：顶层 `*.patch` 的 4 位前缀不得重复；跨顶层/`attic/` 也不得重复。
2. **归档不复用号**：移入 `attic/` 的补丁，其号位视为"退役"。
   - 该号在顶层已空 → 保留原名（例：`attic/0585-hfs-truncate-guard.patch`）。
   - 该号已被新活件占用 → 取归档段 `0633–0643` 的空号（`0639` 已由 2026-11-29 LANE_PATCH5 用于 0676 latch，归档段已满；新归档须先扩段或退役旧件），并在 `attic/INDEX.md` 记 `原号 → 现号`。
   - **活件让号**（原号仍被活件占用、来件是活件）→ 让到 `0644+` 活号段的下一个空号，见 §1.5。
3. **互斥替代只留一枚**：同一 preimage 的两个二选一实现，顶层只留已在实机/链上验证过的那枚，
   其余归档。判例：`0585` vs `0586`、`0602` vs `0603`、`0605(dt2e)` vs `0606(dt2f)`。
   - **2026-11-27 仲裁**：`0602` 是唯一 BT 拒绝语义栈；`0603` 与 `0606-…-replay` 归档后**不得**回到顶层，
     恢复须重新仲裁（`attic/0638`、`attic/0640`）。
   - **2026-11-28 仲裁（PATCH_AUDIT21）**：`0605(dt2e)` 与 `0645(vc-sweep)` 同 preimage `b5f0715`；
     `0645+0651` 是 camera15/17 已 build、已 boot（cam18 180 s）的链，`0605` 归档到 `attic/0605`；
     恢复 `0605` 须同时移除 `0645/0651` 并重新仲裁。
   - **2026-11-28 仲裁（PATCH_AUDIT21）**：`0623(A)` 与 `0624(B)` 同 preimage（post-0622），二者互叠必失败；
     `0625(C)` 建在 B 后像 `b8ebd488` 上（CI `46061555111` success），故**留 B（`0624`）、`0623` 归档**。
     恢复 A 须重基 C 并重新仲裁。
   - **2026-11-28 提升（PATCH_AUDIT22）**：`0625(C)` 是 B（`0624`）的继续而不是二选一，**已进顶层**，
     `index 922d9b1..f382f09`（打包树实测；`b8ebd488..325737a3` 是 lane 树值，不采用）。
     台账见 `PROMOTIONS.json`。
4. **保留块（建议，不强制）**：`0606–0609` 相机 DT 阶梯；`0610–0619` sweetusb；
   `0620–0629` BT；**`0630–0632` lane 落地段（`0630`/`0631` = VIDC，按序成对；`0632` lane 私有未分配）**；
   **`0633–0643` 归档段（`0633` 永久退役，BT tail-resync 留 attic）**；**`0644+` 活号段**
   （顶层当前已用到 `0679`——`0677`/`0679` 是 2026-11-29 让号后的 BT route 活件；`0657` 由 vidc lane 占用，私有，已重基 `adc1620`，未提升）。
   取新号前先跑 §3 的空号查询。
5. **活件撞号（MERGE15 判例）**：两枚都在用的活件撞号时，**在已验证栈里的那枚保留原号**，
   新来件让号（`0595`：BT `aseg-resync` 保留，island 几何件 → `attic/0643`）。
   让号必须同时改引用方（生成器常量、CI 脚本、文档路径）。
   - **PATCH_FIX18 判例（2026-11-28）**：`0651` camera 与 `0651` qseed 撞号，camera 的字节已被 cam15/cam16 两 lane 引用，保留 `0651`，qseed → `0654`；`0648a` 的 `a` 后缀不构成新前缀（`cut -c1-4` 仍是 `0648`），且缺 `diff --git`/`index`，作为活件让到 `0655`；vidc lane 私有件复用退役号 `0633`，提升时改 `0656`。
6. **同字节副本只留一份**：`sha256` 逐字节相同 = 重复件，保留记录在案的那份，删余件并在
   `attic/INDEX.md` 记原路径与哈希（判例：`0640-…superseded` 与 `0641` 同哈希，已删）。
7. **内容等价但字节不同的兄弟版**不复用号、不删：原件归档并标注"被 X 取代（差异仅注释/号）"
   （判例：`0642` 与顶层 `0620`）。

## 2. 行尾规则

- **attic 不是工作区**：生成器/拷贝步骤不得把 `attic/` 当输出目录（`attic/0636` 因此被覆写过，字节已不稳定）。
- 补丁全文必须 LF（`grep -c $'\r'` 为 0）。
- **基线源文件也必须 LF**：`build/lane10-ci/bt/xnu/bsd/dev/sweet_ufs.c` 是 CRLF
  （blob `7e22f58886`，2607 个 CR）。`0600` 在其上 `git apply` 直接失败，
  而 `patch` 会以 fuzz 2 / offset -75 静默落到错行（→ `ead61916`，非 `3ba1d919`）。

## 3. 门禁命令（打包前逐条跑）

```text
ls xnu/patches/*.patch | sed 's#.*/##' | cut -c1-4 | sort | uniq -d      # 必须空
grep -c $'\r' xnu/patches/*.patch | grep -v ':0$'                        # 必须空
grep -L '^diff --git' xnu/patches/*.patch                                  # 必须空
grep -L '^index ' xnu/patches/*.patch                                      # 允许非空：仅提示，无法 blob 门控
for p in xnu/patches/*.patch; do [ -n "$(tail -c1 "$p")" ] && echo "GATE FAIL no final NL $p"; grep -q '\*\*\* End Patch' "$p" && echo "GATE FAIL end-patch $p"; done
# 链式门控（同文件有序段；单枚 --check 必失败属正常）
# dpu:    0648 → 0650 → 0654 → 0655，终态 1811c74 → d60a07f
# vidc:   0571 → 0592 → 0596 → 0630 → 0631 → 0656，终态 adc1620（打包链；lane 子链 0630→0631→0656 仍是 098946b）
#         0657 已重基 adc1620 → 223642b，lane 私有，未进顶层（PROMOTIONS.json pending）
# bt:     0593 → 0595 → 0601 → 0602 → 0620 → 0622 → 0624 → 0625 → 0626 → 0627 → 0628 → 0629
#         → 0632 → 0677 → 0679，终态 0bc76a5（0624/0632/0677/0679 无 index；0679 前像 038bb37
#         = 0677 后像；0622/0624/0625 前像分别为 253607c/e88941a/922d9b1）
# camera: 0570 → 0582 → 0588 → 0589 → 0590 → 0591 → 0599 → 0604 → 0645 → 0651，终态 95a63d7
#         **下一件 camera 补丁必须基于 95a63d7 生成**，不得再基于 b5f0715 或 DT 前树
# fb:     0572 → 0574 → 0580 → 0594 → 0644 → 0646，终态 550aabd
grep -c $'\r' <基线>/{bsd/dev/pandora_bt.c,bsd/dev/pandora_camera.c,bsd/sweet_hfs/core/FileExtentMapping.c,bsd/dev/sweet_ufs.c}  # 必须全 0
# S3 硬门禁（PATCH_AUDIT22 起；失败返回 2，脚本在 xnu/patches/chain_gate.py）
python xnu/patches/chain_gate.py replay --seed <打包基线 git 仓库> --reverse   # 51/51 + 42/42 + 终态，否则拒发
python xnu/patches/chain_gate.py check-log <job.log>                            # 顶层件必须全有 Applying patch:，缺一即 fail
for p in xnu/patches/*.patch; do git apply -p1 --check "$p" || echo "GATE FAIL $p"; done
```

- `git apply --check` 是唯一有效门禁；**`patch(1)` 不能当门禁**：它会 fuzz、
  offset，并在失败时仍然应用其余 hunk（实测 `0603` 在 `0602` 之上 8/10 hunks 被应用、
  `0586` 在 `0585` 之上 fuzz 3 留下 `cab8da33` 的混合树）。
- 含 `index a..b` 的补丁必须落到 `b`；无 `index` 的补丁只能靠上下文，不能做 blob 门控。
- **`index` 必须以打包树为准**：lane 在自己树（含私有补丁/CRLF/额外改动）上量的 `a..b` 不是打包门控值
  （判例：`0644` 原写 `f17db31..a8390ee`、打包基线 `a0a90df` 上实落 `d493317a`，已改；`0592/0596/0656/0646`
  已于 PATCH_AUDIT21 按打包实测重写，见 §4）。
- **门禁只对顶层生效**：`attic/` 是证据库不是打包输入，允许保留原始 CRLF/无头字节（现有两例：`0636`、`0643`）；
  任何从 attic 提升的补丁必须先过 §2 + 本节全部门禁。
- **有序对例外（2026-11-27 起）**：同一 preimage 链上的两枚（现例 `0630 → 0631`）不能逐枚独立 `--check`；按 §4 的链式门控（前像 → `0630` → `0631` → 后像）验证。CI 的 `dxb/patches` 是**累积应用**（vidc8 job 日志 1536–1537 行：先 `0630` 再 `0631`），不受此例外影响。

## 4. 落地记录（滚动）

- **2026-11-27 19:2x（opt-vidc15 lane）**：`0630` + `0631` 成对归档进顶层。
  `0630-pandora-vidc-xtensa-boot.patch` 3,448 B `add97293…`；
  `0631-pandora-vidc-canoe-preset-120b.patch` 4,535 B `12696aed…`（与
  `.temp/opt-vidc13/`、`.temp/opt-vidc14/` 副本逐字节相同）。两者是**有序两连**：
  pre-0630 树 + `0630` → `6bc56fec…`，再 `0631` → `774a6702…`，与两 lane 生成树
  逐字节一致；单独 `0631` 在 pre-0630 树 `@1769` 失败 ⇒ **必须成对，不可拆**。
  回滚 = 删这两枚文件（`.temp` 副本仍在）；下次仓内 CI 会按字典序把它们带进内核，
  VIDC 新增写点只在 `pandora_vidc≥2` 的 boot-arg 下执行（`PE_parse_boot_argn`
  2402 行），其他 lane 只承担二进制位移。
- **2026-11-27 19:2x**：`0632` 由 VIDC 下一单变量占用，仍为 lane 私有
  `.temp/opt-vidc15/0632-pandora-vidc-core-clk-readonly.patch`（1,561 B
  `c14f2617…`，1 hunk，只读保留 `WRAPPER_CORE_CLK=0x4f`），**boot 验证前不进顶层**；
  它与 `0630/0631` 无上下文依赖，但在规范栈里按 `0630 → 0631 → 0632` 累积应用。
- **2026-11-28 00:5x（PATCH_FIX18，host-only）**：号位/行尾/顺序三修，顶层仍 53 枚。
  - `0651-pandora-qseed-rot-probe.patch` → **`0654-pandora-qseed-rot-probe.patch`**：
    CRLF 92 行全部转 LF 后补 `index d26762c..75e043b 100644`（标准序：紧跟 `diff --git`）；4,351 B
    `030746ef…`（LF-only 正文 4,321 B `74833c85…`）。链式 `0648 → 0650 → 0654`
    实测 `837a91b → d26762c → 75e043b`，`-R` 可回退。
  - `0648a-pandora-scanout-default-off.patch` → **`0655-pandora-scanout-default-off.patch`**：
    补 `diff --git`、`index 75e043b..d60a07f 100644`、结尾换行，删 `*** End Patch`；
    597 B `3742c176…`。字典序落在 `0654` 之后，链式 `0648 → 0650 → 0654 → 0655`
    终态 `d60a07f`（与 `0648 → 0648a` 单独落 `c111e11` 区分：`0655` 的 index
    只在完整 dpu 段末尾成立）。
  - `.temp/opt-vidc19/0633-pandora-vidc-qhdr-pack-and-diag.patch` → **`0656-pandora-vidc-qhdr-pack-and-diag.patch`**：
    补 `index 7f4201b..098946b 100644`；12,655 B `23d1baec…`。链式 `0630 → 0631 → 0656`
    实测 `7f4201b → 098946b`，与 lane 的 `gen/b` 逐字节相同；`0632` 不在该链上亦干净
    （lane CI run 580 即 `patch_0632_present=false`）。
  - `0649-pandora-qseed-override.patch` → **`attic/0649-…`**（3,903 B `aafaeb1a…`，逐字节未改）：
    与 `0650` 改同一段（`SC_Q_OP_MODE` 写入），`0648 → 0649 → 0650` 在 `@743` 互相拒绝；
    `0650` 是实机验证过的修复，`0649` 是 boot-arg 试验件，按 §1.3 只留一枚，`0649` 号位退役。
  - 顶层门禁（§3）复跑：`uniq -d` 空、CR 空、缺 `diff --git` 空、缺结尾换行/`*** End Patch` 空；
    CI 字典序单遍 `0630,0631,0648,0650,0651,0654,0655,0656` 全部 `git apply` 干净，
    终态 dpu `d60a07f`、camera `95a63d7`、vidc `098946b`。详见
    `docs/PATCH_FIX18_2026-11-27.md` 与 `.temp/patchfix18/gate.json`。
- **2026-11-28 04:5x–06:0x（PATCH_AUDIT21，host-only）**：index 回归打包链 + 三枚互斥/离链件归档，顶层 **53 → 50**。
  - `0656-pandora-vidc-qhdr-pack-and-diag.patch`：`index 7f4201b..098946b` → **`26eef1f..adc1620`**
    （载荷逐字节不变；12,655 B `a4edd7f1de5fd908…`）。lane 侧 plain apply 结果仍是 `098946b`，只有 blob 门控换真值。
  - `0592-pandora-vidc-pll-rcg.patch`：`cef4d91..c6bff1c` → **`4cba981..d7ccada`**（4,870 B `c063e2f4a0fba78a…`）。
  - `0596-pandora-vidc-pll-cal-l-standby.patch`：`c6bff1c..fb1c05b` → **`d7ccada..3c7a30b`**（7,356 B `f973b05951f80c95…`）。
  - `0646-sweetfb-scanout-flush.patch`：`2b0bdf4..1d09727` → **`0a8cdd4..550aabd`**（2,425 B `f26ae77c41d8dd3d…`）。
  - `0566-sweetfb-rotate-copy.patch` → **`attic/0566`**（1,221 B `e2d94bcbe580b7fc…`）：前像 `fd741f2` 不在 `b7bbf39`
    打包链上，CI 一直静默跳过；已产出镜像不含其改动。恢复须先重基到 `b7bbf39` 并重算后像。
  - `0605-camera-rxcfg-dt2e.patch` → **`attic/0605`**（1,059 B `ccfb7a7c14e5b3bf…`）：与 `0645` 同 preimage，见 §1.3 仲裁。
  - `0623-pandora-bt-drain-no-ack-0622b-a.patch` → **`attic/0623`**（3,344 B `beb9c88f15e964e7…`）：见 §1.3 仲裁。
  - 打包链实测（`.temp/patchaudit21/{chain21,full21,index21}.json`）：50 枚字典序 **正向 50/50、反向 50/50**、
    回到种子逐字节一致；**41/41 带 index 的步全部命中声明前/后像**；12 枚无 index（`0565/0570/0576/0578/0582/
    0584/0597/0600/0622/0624/0630/0631`）只做上下文门禁。详见 `docs/PATCH_AUDIT21_2026-11-28.md`。
- **2026-11-28 06:2x–07:3x（PATCH_AUDIT22，host-only）**：50 链复核 + `0625` 提升 + `0657` 重基 + S3 门禁落地，顶层 **50 → 51**。
  - 复核：审计 21 后的 50 枚在打包种子上正向 **50/50**、反向 **50/50**、`back_to_seed=true`、index **41/41**（`.temp/patchaudit22/full22.json`）。
  - `0625-pandora-bt-drain-window-0622b-c.patch` → **顶层**（3,523 B `57ac6cfdc49b2966…`）：源件无 `index`，按打包树补
    `index 922d9b1..f382f09 100644`，去 index 载荷与 lane 源件逐字节相同。实测 `0624` 后像 = `922d9b1`、`0625` 后像 = `f382f09`；
    **审计 21 预告的 `b8ebd488..325737a3` 是 lane 树值**，不采用。新 51 链正向 **51/51**、反向 **51/51**、index **42/42**、BT 终态 `f382f09`。
  - `0657-pandora-vidc-uc-qtable-pair.patch`：`index 098946b..8187ec0` → **`adc1620..223642b 100644`**（2,441 B `dfde4074aaafa1d9…`，
    载荷不变）；在 `adc1620` 上 0 offset 干净应用、`-R` 干净，后像 `223642b`（124,397 B）。**仍为 lane 私有**：需一次带该 arm 的
    boot + qhdr diag 回读才可提升（台账 `PROMOTIONS.json`）。
  - camera 终态复测 `95a63d7`；§3 已写明下一件 camera 补丁必须基于该 blob。
  - S3 落地：`xnu/patches/CHAIN.json`（51 枚、15 文件、42 步 index、12 枚无 index、终态表）+ `xnu/patches/chain_gate.py`
    （`replay` / `check-log` / `write-manifest`）。实测 replay `--reverse` 51/51、42/42、终态全中、回到种子；篡改终态返回 2；
    缺件/跳过顶层件日志返回 2；allowlist 跳过放行。详见 `docs/PATCH_AUDIT22_2026-11-28.md`。
- **2026-11-29 03:0x（LANE_BT19，host-only）**：顶层 **52 → 54**（`0626`、`0628` 提升；`0627` 19:31 起已在顶层，本轮纳入清单）。
  - `0626-pandora-bt-stream-gap-observe.patch`：源件 4,939 B `2f3a79d2…` 无 index；按打包链补 `index f382f09..ba9bfce 100644`（4,969 B `1044bb33…`，去 index 载荷与源件逐字节相同）。
  - `0627-pandora-bt-freshness-e.patch`：23,556 B `35369df2…` 原字节保留，`index ba9bfce..47e4d2c`；其 ROM_SILENT replay 路径含重复 `arbitrate` 调用，由下一枚修正（不重写历史身份）。
  - `0628-pandora-bt-drop-duplicate-arbitrate.patch`：429 B `50d4ea8e…`，`index 47e4d2c..b31d3b2`，单 hunk 删一行；最终 `bsd/dev/pandora_bt.c` 终态 **`b31d3b2`**，`r = bt_peri_arbitrate_v3_stream();` 精确计数 **1**。
  - 门：`write-manifest` **54/54、index 45/45、no_index 12**；`replay --reverse` **54/54 正向 + 54/54 反向、back_to_seed=true**、`failures=[]`、15/15 终态（仅 BT 由 `f382f09` → `b31d3b2`，其余 14 项不变）。台账见 `PROMOTIONS.json`（新增 0626/0627/0628 三条）。
  - 边界：**0 CI dispatch / 0 push / 0 boot / 0 flash / 0 设备·队列·锁动作**；备份与日志在 `.temp/lane-bt19/`。

## 2026-11-29 09:18–10:48（LANE_USB28，host-only）

- `0660-sweetusb-composite-iad.patch`（2,221 B `ba043fe8f58935d6…`）：顶层新增，**尚未写入
  `CHAIN.json` / `PROMOTIONS.json`**。前像 = 0573 后像 `6d83623`（`33ce07fb`，64,677 B），后像
  `778cdf9`（`106aac15`，64,837 B）；2 hunk，`ud_carplay_cfg_desc` 109→117 B，IAD
  `08 0b 01 02 02 0d 00 00` 位于描述符 offset 32，断言改 `must_be_117`。提升前需 replay 并把
  `bsd/dev/sweet_usb.c` 终态记为 `778cdf9`。**0 CI / 0 push / 0 boot / 0 设备动作**；门与配方见
  `docs/LANE_USB28_2026-11-29.md`。

## 2026-11-29 10:23–11:53（LANE_USB29，host-only）

- **撞号裁决**：VIDC `0660-pandora-vidc-cpspan-qtable.patch`（`ci/20261129-vidc19b`，已构建取证）
  保留 `0660`；lane28 的 `0660-sweetusb-composite-iad.patch` **让号**，顶层原件删除。
- `0674-sweetusb-composite-iad.patch`（2,320 B `19fd741e…`）：重基到全链终态 `803cb68`，前像
  `803cb68` → 后像 `8537c8a`（74,333 B），composite 109→117 B、IAD@32、断言 `must_be_117`。
- `0675-sweetusb-ncm-personality-iad.patch`（1,456 B `8c38996a…`）：前像 `8537c8a` → 后像
  `5957666`（74,513 B `56a8bf4c…`），NCM personality 86→94 B、IAD@9、断言 `must_be_94`；
  `ncm_verify_c.py --require-composite` **95/0**（原 93/2）。
- `0672`/`0673` 仍留 VIDC stub 及其配对；提升前需一次全链 replay，`bsd/dev/sweet_usb.c`
  终态改记 `5957666`。**0 设备动作 / 0 锁**；详见 `docs/LANE_USB29_2026-11-29.md`。

## 2026-11-29 18:0x–19:0x（LANE_PATCH5，host-only）：0676 裁决 + CHAIN 58/59/60 账

- **裁决**：保留 `0676-sweetusb-dwc3-txfifo.patch`（3,225 B `85212307…`，5 hunk，`index 5957666..fd5955b`）；
  `0676-sweetusb-ncm-tx-latch.patch`（6,160 B `c14513dc…`，12 hunk，**无 `diff --git`/`index`**）归档为
  **`attic/0639-sweetusb-ncm-tx-latch.patch`**（0633–0643 归档段唯一空号）。字节未改，sha256 仍 `c14513dc…`。
- **依据**：dwc3 已在镜像 `970f7716`（0674+0675+0676-dwc3）单靴取证：`0x84` 255 NTB / 171,452 B、
  ring 无 `EP9 FIFO4 depth 0` ⇒ FIFO4 有深度且 EP9/FIFO4 数据面成立；latch 只有静态门 40/40 + 仿真 10/10，
  无 boot/CI。两者同 preimage 且双向互斥（dwc3→latch `sweet_usb.c:223`，latch→dwc3 `:983`），只能留一枚。
- **CHAIN 账（硬实测，`.temp/lane-patch5/`）**：
  - **58** = 55 旧链 + `0674` + `0675` + `0676-dwc3`；write-manifest 58/58、index 49/49、no_index 12，
    正向+反向 replay `failures=[]`，`sweet_usb.c` 终态 `fd5955b`、BT 仍 `aaf3359`。
  - **59** = 58 + `0632-pandora-bt-reset-ack-subcmd3`（无 index）；BT 终态 `be352ad`。
  - **60** = 59 + `0633-pandora-bt-route-0x19-fire-and-forget`（无 index）；BT 终态 `038bb37`。
- **重编号**：顶层 `0633-…route-0x19` 与 `attic/0633-pandora-bt-aseg-tail-resync.patch` 撞号且落在归档段，
  必须让号。若保留在活链，改 **0677**（0676 之后的下一活号，0677 未被占用；`0657` 是 VIDC pending）；
  若未过 BT 单靴，先移到 lane 私有目录，不占顶层号。此后新活件从 **0678** 起。
- **关键口径**：`chain_gate.py` 的 `patch_list` = 顶层全部 `*.patch`，58 枚 manifest 在顶层为 59/60 枚时
  会被 `top-level set differs` **硬拒**。因此 **58 是 USB 段子链，不是当前顶层 manifest**；当前顶层（0676 归档后）
  = **60**。若 lead 要 58 为唯一真值，必须把 `0632`/`0633` 移出顶层（非删除）；本 lane 未擅自移 BT 件。
- **边界**：host-only；0 CI / 0 push / 0 boot / 0 flash / 0 adb / 0 锁 / 0 队 / 0 指针。仅移动 1 个补丁 +
  更新本文件/attic INDEX + 报告；`CHAIN.json`/`PROMOTIONS.json` 未改。详见 `docs/LANE_PATCH5_2026-11-29.md`。

## 2026-11-29 20:4x（LANE_CARPLAY52，host-only）：0678 ep2 RX rearm after SET_CONFIGURATION

- `0678-sweetusb-rx-rearm-setconfig.patch`（4,851 B `47fd042cdc045066…`，1 文件 **80+/2−**，
  `index fd5955b..d69a28e`，9 hunk）：SET_CONFIGURATION(1) 在 `ud.configured` 已真时不再空返回——
  `ud_rx_end()`（`DEPCMD_ENDTRANSFER | HIPRI_FORCERM`，resource index 取自 STARTTRANSFER 结果）后
  `ud_rx_arm()`；新增 `rx_busy/rx_rsc`，`ud_rx_done()` 对无武装完成事件直接忽略，bus reset 清零。
- 前像 = 全链终态 `fd5955b`（`65ea66ae…`，75,288 B），后像 `d69a28e`（`63798f69…`，77,675 B）；
  `git apply --check --whitespace=error-all` rc=0，`carplay44_merge_gate.py source` **13/13**。
- 顶层 patch 数 **61→62**；`CHAIN.json`/`PROMOTIONS.json` 未改，提升前需 replay 并把
  `bsd/dev/sweet_usb.c` 终态记 `d69a28e`。**0 CI / 0 build / 0 boot / 0 设备动作**；
  详见 `docs/LANE_CARPLAY52_2026-11-29.md`。

## 2026-11-29 21:56–2026-11-30 00:2x（LANE_PATCH9/11 执行 + LANE_PATCH13 收口，host-only）：0633→0677、0634→0679 + A2 补头 + CHAIN62

- **A1（21:56:11）**：成对让号 `0633-…fire-and-forget` → `0677-…`（5,136 B `43994bac…`）、
  `0634-…quiet-open` → `0679-…`（2,771 B `e4a7703b…`），`bytes_unchanged=true`；
  receipt `.temp/lane-patch9/apply-receipt.json`。
- **A2（22:39:06）**：`0679` 补 `diff --git a/bsd/dev/pandora_bt.c b/bsd/dev/pandora_bt.c`，
  2,771→2,828 B `778dff55…`，hunk 正文与 A1 原字节逐字节相同；receipt `.temp/lane-patch11/apply-a2-receipt.json`。
  **§3 的 `grep -L '^diff --git'` 自此收空**（0679 仍无 `index`，属允许的 15 枚）。
- **CHAIN62（22:42:11）**：`write-manifest` 62/62、index 50/50、no_index 15；`CHAIN.json`
  sha `372fcd583e2b23463cf3ed1c5a4a7bfbdcd1f2da489e803044443eb161fa625c`（与
  `.temp/lane-patch11/CHAIN-A2-62.json` 逐字节相同），62 条 sha 与顶层实文件全等。
- **复核（LANE_PATCH13，23:59–00:2x）**：顶层 62、前缀重复 0、CR 0、缺末行 NL/`*** End Patch` 0、
  顶层×attic 撞号空、顶层 `0633/0634` 不存在、`0674…0679` 保序、`0680` 空；正向+反向 replay
  `failures=[]`，BT 终态 `0bc76a5`、USB `d69a28e`，反向回种子树 `b503f69a`。
- **未提升**：0677/0679 无 CI/无 boot，`PROMOTIONS.json` 未写；下一活件从 **0680** 起，
  `0633/0634` 退役号不复用。
- **边界**：host-only；0 boot / 0 fastboot / 0 adb / 0 flash / 0 fw·卷·指针写 / 0 CI / 0 push /
  0 锁 / 0 队；本 lane 只复核+登账，未改补丁字节。详见 `docs/LANE_PATCH13_2026-11-29.md`，
  证据 `.temp/lane-patch13/`。

- **2026-11-30 01:1x–01:5x（LANE_PATCH14，host-only）**：0677/0679 提升入台账 + CI 等价门落地。
  - 门禁复跑（`.temp/lane-patch14/gates.log`）：顶层 **62**、前缀重复 **0**、CR **0**、缺 `diff --git` **0**、no_index **15**（允许）、缺末行 NL / `*** End Patch` **0**、顶层×attic 撞号 **空**、`0674…0679` 保序、`0680` 空、顶层无 `0633/0634`。
  - 链门（`.temp/lane-patch14/replay.log`、`replay-fwd.log`）：正向 **62/62**、index **50/50**、反向 **62/62** 回种子 `b503f69a`、`failures=[]`；终态 BT `0bc76a5`、USB `d69a28e`、camera `95a63d7`、dpu `d60a07f`、vidc `adc1620`、fb `550aabd`。
  - **CI 等价门**（本机无 `gh`、仓无 remote，故 0 dispatch）：按 `xnu.yml` 原文 staging `cp xnu/patches/*.patch dxb/patches/`，再按 `dxb/build.sh` 的循环 `git apply --check` → 打印 `Applying patch: <path>` → `git apply`，种子 `b503f69a`。结果 **applied=62 / skipped=0**（`ci-apply.log`），`chain_gate.py check-log --strict-extra` **`failures=[]`**，应用树 `9f9554e…` 与正向 replay 树**逐字节相同**；`0677` 位次 60/62、`0679` 位次 62/62，日志 **0 处** `0633/0634`。
  - 提升台账：`PROMOTIONS.json` 增两条 `promoted`（0677 `43994bac…` 5,136 B；0679 `778dff55…` 2,828 B），均 `top_index=null`（no_index 项），并记 `ci_gate`（含 `real_job: none dispatched`）；policy 行同步为 62/62 + 50/50，并补 no_index 口径。
  - 反向单证：`0679 -R` 干净落到 `038bb37`、`0677 -R` 干净落到 `be352ad`（`ci-reverse-0677-0679.log`）。
  - 边界：0 boot / 0 adb / 0 flash / 0 卷·fw·指针写 / 0 CI dispatch / 0 push；写入面 `.temp/lane-patch14/**`、`PROMOTIONS.json`、本节与 `docs/LANE_PATCH14_2026-11-30.md`；`CHAIN.json` 未改（`372fcd58…`）。下一新活件仍从 **0680** 起。
## 2026-11-30 → 2026-12-06 补记（sl-attic-ledger 提案稿 2026-12-06T14:48Z，owner 应用时按实复核）

- **补记草案（lane-numbers-backfill，2026-12-06）**：本节自 sl-attic-ledger 提案稿 `.temp/fleet-sl-attic-ledger/LEDGER_BACKFILL_PROPOSAL_2026-12-06.md` §2 逐字转制
  （事实口径=提案 2026-12-06T14:48Z 直读实测；行尾按本文件现势 CRLF 落盘，提案稿为 LF；草案补丁=`.temp/lane-numbers-backfill/NUMBERS_BACKFILL.patch`）；
  本 lane 0 补丁字节改动 / 0 链写入 / 0 CI dispatch / 0 设备触碰，待 owner 按实复核后随 change-set 同 commit 落账。
- **2026-11-30 22:50+08**：`0683-sweetfb-tear-check-and-fill-inval.patch` 落顶层（7,769B `f03a991e…`）。
  **撞号遗留**：`attic/0683-sweetfb-logical-bootarg.patch`（1,528B `c306303b…`，12-02 03:09+08 入 attic）与顶层 0683 同号，违反 §1.1；
  归档段 0633–0643 已满（§1.2），处置=扩段让号并在 INDEX 记"原号→现号"，或 owner 仲裁退役其一。
- **2026-12-02**：`0684-iokit-unstub-matching-inband.patch`（BT V34 线）入链：branch `ci/20261206-bt-v34-0684`、commit 3893bd49、CI RUN 47581436020 success（docs/BT_LANE_2026-12-05.md §7.1）。
  `0690-pandora-bt-hci-probe.patch`、`0706-pl-flush-bounded.patch`、`0707-pandora-ipa-gaps.patch` 相继入链
  （0706/0707 出处 docs/BASEBAND_PATCH_2026-12-02.md：CHAIN 66→68 staged PASS 68/68；各自落地 CI run 号待 owner 补）。
- **2026-12-03/04**：`0720-sweetusb-ncm-xfer.patch` 入链（USB 线 terminal e9a65ef7 口径见 island usb 报告）。
- **2026-12-06 07:10:27Z**：**0721/0722/0723 NCM TX 原子 change-set**（commit f31886dd2f，8 文件 = xnu.yml 三 pin + 0721/0722/0723 add + CHAIN 74 + SPINE + attic/0730 + INDEX；
  0721 `3157aa62…` / 0722 `0373e68b…` / 0723 `d50171ae…`）；CHAIN 71→74；CI 47618896251、47620016459 失败（P7 pin 误取 0730 单文件 sha `1ba9a502`）→ 47621779266 success。
  同 commit **0730 归档 attic**（903B `1ba9a502…`，INDEX 已有行；该件 06:22Z 曾半途插顶层致 P1/P2 FAIL，agent-16 F8 为证）。
- **2026-12-06 07:05–07:56Z**：**0724-pandora-gpu-smmu-classify**（9,378B `18b3315d…`，top_index `406425b..0fac49b`，双 lane 独立重基逐字节一致，PROMOTIONS.json 有完整条目）；
  CHAIN 74→75（`fe866df5…`）；commit 052fe084；CI RUN 47625301718 success（08:29:29Z，全步绿）。
- **2026-12-06 08:34:58Z → 14:29:11Z**：`0727-sweetusb-iap2-reject-unlock.patch`（500B `d1c2a99c…`）先落盘未入链（76 盘/75 链半落态，本地 P1/P7 红约 5.9h；
  本 lane 14:3xZ 曾观测该态并复算 76 枚 P7 manifest=`68e14cf6…`）；14:29:11Z CHAIN 75→76（`65e06dd6…`，generated 22:29:10+0800），
  14:46Z SPINE/workflow re-pin（PATCH_SHA256=`68e14cf6…`，本 lane 独立复算一致）。**0727 来源与 PROMOTIONS 条目缺**，待 owner 补。
- **§1.1 断言现势**：自 2026-12-02 起"顶层×attic 前缀不重复"**不再成立**（0683 双注册，全量比对仅此一例）；
  上一次绿 = LANE_PATCH14 gates（.temp/lane-patch14/gates.log）。修复后应把该断言改为机器门（preflight P 级或 chain_gate 子命令），不再依赖手工断言。
- **已知未修设计缺口（建议新节）**：**V8-3** = `0723-sweetusb-tx-start-reject` 布尔返回合并"拒绝/未知"，恢复路径可能覆盖在途 DMA；
  修复方向=三态返回+锁存或端点看门狗。证据 `.temp/usb-lanev8-20261204/`（V8 host harness 四路径绿、mutations=1 在案），
  记录 = `.temp/fleet-watch-usbpreflight/report.md` L69/L179/L196。该缺口为 0721-0723 运行时验证单的一部分（watch-usbpreflight2 任务面，未执行）。
- **0731 备忘**：`0731` 被 gpuopt artifact 文件名占用（`artifacts/0731-gpu-smmu-classify.patch` = 0724 源件别名），未成顶层号；扩段/取号时避开混淆。
- **0680/0681/0682 缺口未闭（本 lane 2026-12-06 写稿时在盘实测，仅记在盘态、非落地事实）**：0680=4,637B a892b15157d812e1 mtime=2026-12-02T09:44:32.861Z、0681=1,346B e50264d63d7be3d8 mtime=2026-12-02T09:44:32.861Z、0682=1,908B fde6314c798e483b mtime=2026-12-02T09:44:32.863Z；
  提案 G1 列三者无台账且提案 §2 未给三号条目（落地时间/commit/CHAIN 证据缺）；本草案不代拟，待 owner 补证后另行追加。
