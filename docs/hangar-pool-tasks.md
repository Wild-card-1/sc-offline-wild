# 机库资源池化改造 — 任务清单 v2

> 目标架构：机库与玩家解耦。机库是按尺寸分组的资源池；召唤 = 从目标尺寸的池里按顺序取一个空闲 pad（没有实例就新建），存船 = 还回池。
> 三条不变量：**一船一 pad**（互不顶替，满了就拒）、**玩家 ≠ 船**（船 spawn 后玩家自己过去，不做 relocation）、**无会话记忆**（取消偏好，每次按顺序分配）。

## P0 — 探明尺寸刻度与资源表

> 静态部分已完成，详见 `docs/p0-static-test.md`。运行时 dump 并入 P1 首次实测。

- [x] IDA 确认 gateway slot 的 size 字段（`slot+0x20`）→ Orison S8/M5/L5/XL3，4 个不同 `instanceClassGuid`
- [x] 确认 ship size ↔ pad size 映射：船侧是**需求** 2/3/5，gateway/pad 侧是**容量** 2/4/5/6，规则为 `capacity >= demand`
- [x] 定位正确的 pad 容量字段：landing area 组件 `+0x18 → params +0x18`（`sub_143474C60`），兜底全局 `LandingPadSize` 表
- [x] `ResolveHangar` 尺寸定义已修正（见 P1，`PadCapacityOf` 读 `params+0x18` / `+0x68`）；按用户要求不加入运行时 dump
- [ ] **验收**：P1 实测召唤小船/大船；若大船仍无可用 pad 才进入 P2（无 dump，靠 `[Fix] No pad with capacity >= N` 与 `[HangarMgr] size N -> capacity M -> pad` 日志判定）

## P1 — 删换船 + 去偏好 + 同尺寸顺序分配（代码完成，待实测）

- [x] `hangar_manager.cpp`：删 `g_last_used_hangar_id` / `kHangarNoPreference` / `preferredHangarId` 参数
- [x] 分配改为**按固定顺序**：`ChoosePad` 先取 `capacity>=shipSize` 的最小容量组，再按注册顺序取第一个空闲未占用 pad
- [x] 新增 `g_assigned[pad]` 去重表：分配时置位（键 = request+0x08 的 stored id），存船完成 `HangarReleasePad` 清除（stored/live 双键），60s TTL 兜底；顺序分配时跳过已置位 pad
- [x] 容量用尽 → 直接拒绝（`return 0`，orig 不调用），不排队、不顶替
- [x] `GateLanding`：去掉 `g_last_used_hangar_id` 保存/恢复，改用 `HangarProbe` 只判定不占用
- [x] `services.cpp`：删 `newState==3 && before.state==4` 整段抢存与 switch 计数；保留 rc20 / wipe 拦截 / rc21 / rc22
- [x] `fleet.cpp/.h`：删 `FleetQueueHangarStore` / `FleetPadOccupant`；保留 `Hook_StoreToken` + `RunHangarStores`，成功时调 `HangarReleasePad`
- [x] `hangar_manager.h` / `hooks.h` / `dllmain.cpp`：清理导出与调用
- [ ] **验收（待实测）**：小机库 123 依次停满、互不顶替；第 4 艘拒绝；无第二次点击、无 `PlayerChangingShip`

## P2 — 按需建新机库实例

- [ ] IDA 定位复用分支 `0x398E4EC` / `0x39759B6`，把"已有实例"判定改成按尺寸区分（不 NOP、不加 cvar）
- [ ] IDA 找 landing area token 的注册点（写 `atc+0x3B8/0x410/0x448` 的调用点）
- [ ] 实现"按 size 选 gateway slot"：替换 `sub_1439BFD20` 的最小 slot 选取为按尺寸取对应组
- [ ] 实现"池里无实例 → IIM 建 hangar OC → 等 token 注册 → 回到分配"闭环
- [ ] 建实例失败时拒绝请求，不留半注册 token
- [ ] **验收**：大厅召大船 → 建出大机库 → 船出现在大 pad，无 UI 报错

## P3 — 玩家与机库解耦验证

- [ ] 玩家留大厅时，大机库船正常 spawn（不依赖玩家在该 zone）
- [ ] 玩家自己走过去后能坐进船、起飞
- [ ] 跨 zone 存船：`location` 属于新实例，存完在 ASOP 列表正确显示
- [ ] 大厅终端列出全部尺寸并召唤（`docking limits -1/-1` 已满足）
- [ ] 全链路回归：小船×3 → 大船 → 存储 → 再召唤，无死锁、无顶替、无残留 token

## P4 — 定位机库显示名函数（最后做）

- [ ] 在 Game.log / 二进制里找 UI 实际显示名（如 `xxx的小型机库`），确认是本地化字符串还是运行时拼装
- [ ] IDA 从字符串引用反查：本地化 key → 格式化函数 → 传入的 hangar/gateway 名字来源
- [ ] 确认要改的是哪个字段（hangar instance 名 / gateway 名 / landing area 名 / UI 显示层）
- [ ] **验收**：能回答"改哪个地址能把 `xxx的小型机库` 换成想要的名字"，给出函数地址与参数来源

## 依赖关系

```
P0 → P1 → P2 → P3 → P4
```

P0 dump 随 P1 一起实测；P2 需单独 IDA 探查；P4 属显示层，可在功能全通后再做。

---

## 残余问题精修（Q 系列，来自交接提示词）

> 纪律：每条按「核实方法 → 结论（附反编译证据）→ 是否已改 → 验收判据」闭环；禁止运行时 pad dump；地基类 Q1/Q2/Q3 不闭环不得进 Q4+。忽略 Q7（保持已删换船逻辑的现状）。

- [x] **Q1 实体类型区分**：landing pad（KIND 2）纳入池，docking port/tube 排除。报告 `docs/q1-landing-docking-split.md`。证据 `sub_14318AAD0`/`sub_140327240`/`sub_1403271A0`/`sub_1450B6CF0`。已改 `hangar_manager.cpp`（`AreaTypeOf` + `PadCounts` 聚合计数），W4 零警告 + 完整构建 + 部署（sha256 abbf4ac3…）。待实测。
- [x] **Q2 token+0x00 语义钉死**：证明解引用对象是 landing area 组件而非 entity id，禁止"碰巧同址"搪塞。报告 `docs/q2-token-area-component.md`。证据 `sub_1451F2AE0`（vtbl+912 查组件 → 写 token → `sub_14047E830(a1+119,..)` 入池）/`sub_1450B6CF0`/`sub_1403A01C0`/`sub_145138710`/`sub_140327240`（`(id & mask)-6` 编码）/ `sub_1403D2B20` / `sub_143474C60`。逻辑无需改，注释已固化；构建通过，DLL 与 Q1 版仅 4 字节时间戳不同（代码段一致），新 sha256 `ecbccada…`，Q1 版备份 `dinput8.dll.bak-20261202-preQ2`。
- [x] **Q3 容量 vs docking class 兜底**：只有指针解引用失败才走兜底；解引用成功读出 0 按合法空处理，不当哨兵。报告 `docs/q3-capacity-vs-docking-fallback.md`。证据 `sub_143474C60`（+0x18 原样返回）/ `sub_145ED7870`+`sub_145ED7DB0`（dock 用 signed `>=0`，0 合法、负值才兜底全局表）/ `sub_144B38760`。已改 `PadCapacityOf`：cap 主读独占 `__try`，0 直接返回不 fall-through；dock 兜底仅由内层 `__except` 触发，判据改 signed `>=0`。**按用户要求未编译未部署**（RUN 仍是 Q2 版 `ecbccada…`）。
- [x] **Q3 补充（EntityId 双基址 + 三态）**：报告 `docs/q3-entityid-layout.md`。证据 `sub_1403DA8D0`（vtbl+0x130 转发）/`sub_140327240@0x14032728e`（`lea rbx,[r10-6]`）/`sub_1403271A0@0x1403271d2`（同一 `+2`/`+4` 字段）/`sub_1451F2AE0@0x1451f2b57`（虚调用吃 payload）/`sub_143201580@0x143201b2d`（GetClass 吃 payload）/`sub_145ED7870@0x145ed7bc7`（`sub_143474C60(id&mask)`）/`sub_143474C60`+`sub_1403D2B20`（`*(*(payload+0x18)+0x18)`）。结论：`EntityFromId` 返回身份记录 = payload−6，**容量链必须 +6**。`params+0x18` 值域含 0/1，废除 `[2,6]` 白名单与 `1→0` 归一；`+0x3C` 不读（0 处 xref）。已改 `hangar_manager.cpp`：新增 `kRecordToObject`/`EntityObjectFromId`，删 `params+0x68` 兜底，`PadCapacityOf` 改 `CapState{Fail,Zero,Valid}` 三态。**按用户要求未编译未部署**（RUN 仍是 Q2 版 `ecbccada…`）。发现未改：`ClassFromEntity` 同样差 6 字节，留单独验收。
- [x] **Q4 容量全不可读时误拒**：区分"实体库未就绪（放行/重试）"与"确认无匹配 pad（拒绝）"；可直接消费 `ReadPadCapacity` 的 `CapState`。已改 `hangar_manager.cpp/.h`：新增 `PadReadyState{NotReady,Empty,Occupied}` + `CheckPadReadyState(padId, shipSize)`——`Fail`→NotReady（不读容量）、`Zero`→Empty、`Valid && cap>=ship`→Occupied、`Valid && cap<ship`→NotReady（并入 Fail 返回，不单开分支）；`padId==0` 前置返回；无符号比较、无兜底、无 `EntityFromId`。已编译（VS 17 2022 Release x64，`hangar_manager.cpp` 零告警）并部署，sha256 `ba449209…`，Q2 版备份 `dinput8.dll.bak-20261203-preQ4`。
- [ ] **Q5 去重表释放键 + 起飞归还**：实测释放命中；takeoff/Occupied→Free 加显式归还，TTL 降为最后防线
- [ ] **Q6 大船取船链路**：结合 Q1 明确带对接口大船走对接流程，不再进 pad 容量比较
