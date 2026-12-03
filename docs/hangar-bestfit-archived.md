# hangar best-fit 分配逻辑归档（2026-12-03）

> 状态：**已归档（removed）**。取船/离港的 pad 分配完全走引擎原生
> `FindValidToken` first-fit，mod 不再 steering、不再过滤、不再拒绝。
> 本文保留全部关键结论，供后续（第三步：PlayerChangingShip 接管）直接取用。

## 1. 归档范围（本 patch 删除的内容）

| 已删除 | 原职责 |
|---|---|
| `ChoosePad` / `CollectPads` / `PadRef` / `PadCounts` | best-fit 选 pad：最小可容纳容量组内第一个 Free 且未提交的 pad |
| `ReadPadCapacity` / `PadCapacityOf` / `CapState` / `LogCapDiag` / `GuardedReadDword` | pad 容量三态读取（Fail/Zero/Valid）+ 诊断 dump |
| `ShipSizeOf` / `ShipSizeHierarchy` / `RememberSize` / `g_cachedSize` / `ClassFromEntity` | 船尺寸多级解析（class/vehicle → request+0x98 → entity class → session cache） |
| `AreaTypeOf` / `AreaType` | token→landing(KIND 2) vs docking 分类 |
| `IsAssigned` / `AssignPad` / `g_assigned[]` / `HangarReleasePad` | 会话内 pad 提交去重表 |
| `Hook_AcceptPad`（detour 0x50B6CF0） | FindValidToken 逐 pad 谓词：只在 `g_inRequest` 且 pad != `g_prefPad` 时拒绝 |
| `Hook_RequestHangar`（detour 0x51FE3D0） | `RequestHangarInstance` 前置：算尺寸 → ChoosePad → 设置 `g_prefPad` steering |
| `InstallHangarManager` | 安装上述两个 detour（dllmain 不再调用） |
| `HangarManagerGateAny` / `HangarManagerGateLanding` | retrieve 入口 / RequestLanding(0x51FF5A0) 的"无空闲 pad 拒绝"门 |
| `ResolveHangar` / `HangarProbe` / `HangarShipSize` / `HangarPadCapacity` / `CheckPadReadyState` / `PadReadyState` / `HangarManagerEnabled` | 公开 API 与 Q4 三态就绪分流 |
| `EntityFromId` / `OwnedVehicle` / `OwnedOccupiedPad` / `LocalPlayerId`(本文件) | 仅被上述链路消费的查询工具 |

**保留**（hangar_manager.cpp 现在只剩这些）：
`CopyTokenRef`、`HangarFreePadToken`（Store 成功后释放 token）、
`HangarRebindPadToken`（P3，spawn 后 token rebind 到新实体 id）、
`CurrentAtc`/`AtcFromRegistry`（token 列表遍历的入口）、
`services.cpp` 的 ChangeTokenState hook（wipe 守卫 + ghost-Reserved 守卫）。

## 2. 关键信息：pad 的容量究竟是哪个字段

三个候选，两个是错的，一个是引擎真正的决策输入：

### ✅ 正确：landing area component 对象 `+0x20C`（int32，"final docking class"）

- `InitProperties`（`sub_145ED7870`）写入：取值优先级
  1. asset 值 `params+0x68`（**当且仅当 signed >= 0**）；
  2. 几何 fallback `sub_144B38760`（取 "LandingPadSize" 各项最大值）——Orison 全家 pad 的
     `params+0x68` 为负，全走这条；
  3. `[DOCKING CLASS OVERRIDE]`：来自**被引用实体**（`this+0x3C8/968` → 那个实体的
     `params+0x18` 经 `sub_143474C60`），即 kiosk/hangar 主实体上配置的机库尺寸。
- 读取入口：getter `sub_145EB9E70(this, 1)`；跨候选比较在 `sub_1431C9E30`。
- **船尺寸刻度**：`sub_144B3B5A0(class, vehicleId)` → 2 Small / 3-4 Medium / 5 Large / 6 XL，
  直接与 `+0x20C` 比较。

### ❌ 错误候选 1：`params+0x68`

只是 asset 层的原始值。Orison 5 个 landing pad 全为负（走几何 fallback）。
早期把它当容量导致"5 zero → fail-open"。

### ❌ 错误候选 2：`params+0x18`

通用 size/sorting tick（**float**，实机 5 个 pad 全读 1.0）。
P2 曾把它当容量，造成 `size 5 > max 1` 把所有取船拒绝（16:51 那次事故）。
`sub_143474C60 = *(*(a1+0x18)+0x18)` 只有**作用在被引用实体上**时才产出容量语义，
作用在 pad 自身就是 tick。

### ❌ 错误候选 3：entity record `+4`

是 entity KIND 枚举（0..4，2 = landing area），只能用于"是不是 landing pad"的
池成员判断，绝不是 docking class。

## 3. 引擎原生的 pad 分配规则（现在全权负责）

`FindValidToken` / `FindValidLandingEntity`（ATC_DataManager）：

1. 遍历 token 列表（注册顺序）。
2. **同玩家占用 + 新船装得下** → 结果 `ChangingShipOnPad`（换船）：先把旧船
   `QueueDespawnShip`（reason `NewVehicleRequestedOnSamePad`）→ token
   `Occupied → PlayerChangingShip(3)` → despawn 旧船存储 → spawn 新船。
   **离线死锁**：存储走 ShardApi → `ATC_CleanupFailed_ShardApiUnavailable`
   → token 卡 3 → 新船永不 spawn（2026-12-03 09:19:29–47 实测）。
3. **被占 pad 装不下新船** → 跳过该 token → 下一个 Free pad
   （12:19–12:24 实测：Freelancer 停 MediumFront，600i 自动开 LargeTop，互不冲突）。
4. 其它 first-fit + 自身 admission（`FindValidToken` 校验、`IsVehiclePermittedInArea`
   要求 `matchingVehicleId[1]` 才给面板 Store 键）。

即"**尺寸满足走换船、不满足开新 pad**"就是引擎原生语义，mod 无需实现分流。

## 4. 归档原因：三次实测教训

1. **硬拒绝毁掉取船（NoPermissionTokens）**：早期 ChoosePad 拒绝全部 token
   → 引擎把整个 retrieve 请求判为无权限。
2. **错误容量 + 确认拒绝（overflow）**：P2 用 `params+0x18`（float 1.0）当容量，
   "可读但全小于船"分支把每次取船打回（16:51）。
3. **steering 无净收益**：fail-open 后 steering 仅剩"偏好"作用；而引擎原生规则
   已经覆盖用户目标（换船/换 pad 分流），mod 分配链只剩风险没有收益。

辅助教训（token 工具保留的原因）：Store 后引擎 `4→6` 被 wipe 守卫吞掉 → token 永久
Occupied → 必须 `HangarFreePadToken`；rc12 接管 spawn 不跑引擎 `4→4` rebind → 必须
`HangarRebindPadToken`，且**匹配键必须是 vehicle（token+0x10 == stored id）**，
token+0x00 是指针编码的 component id，与 fleet 侧 entity id 永不相等。

## 5. 布局速查（继续有效的结论）

- `SATCPermissionToken`：`+0x00` LandingArea component EntityId（指针编码，
  ≠ 机库实体 id，≠ 裸对象指针）、`+0x08` owner、`+0x10` vehicle、`+0x94` state
  （0 Free / 3 PlayerChangingShip / 4 Occupied / 6 Reserved）。
- token 列表：ATC `+0x3B8/0x3C0` landing、`+0x410/0x418` docking、`+0x448/0x450`
  loading；16 字节 shared_ptr，payload 在 `[p]`；ATC 注册表
  `qword_14A253578 / xmmword_14A253580`，步长 8。
- `ChangeTokenState(atc, tokenRef, state, owner, vehicle, ...)` RVA `0x50D2FB0`：
  **callee 会消费传入的 shared_ptr**（`sub_1402C5DD0`），调用方必须 `CopyTokenRef`
  供拷贝、且绝不能再 Release（多释一次 → token 析构 → ClearToken 崩
  `+0x397D5B`）。
- EntityId 两层语义与 tag 编码坑：见 `docs/q3-entityid-layout.md`。

## 6. 恢复方法

git 历史里 `ea1e496`（fail-open 最终态）与更早的 `63ddf85`（best-fit 完整体）都在，
`git-archive/` 有对应 patch。若第三步接管换船后重新需要尺寸比较，
按第 2 节的字段结论直接读 `object+0x20C`，不要再碰 `params+0x18/0x68`。

**2026-12-03 换船判定（rc25）**：两个只读器已按第 2 节结论恢复，仅用于换船判定，
不参与选 pad——`HangarPadClassOfVehicle` 读 `token+0x00&mask → +0x20C`，
`HangarPadInteriorRef` 读同一对象 `+0x3C8`（引用实体 → gateway）。船侧尺寸按
`sub_144B3B5A0(class, 0)`。玩家/机库归属用 IIM 的实例查找（`0x38ECC90` /
`0x39CAD80` / `0x3D5470`）比较 instance GEID，等价于引擎的 `playerInside` 而不调用
有副作用的 `TearDownConditionsMet`。两入口（终端 kiosk / 大厅面板）共用同一决策：
在 pad 所属 instance 内不判尺寸，其余按容量且未知当装得下。
