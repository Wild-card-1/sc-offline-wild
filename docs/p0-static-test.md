# P0 静态测试报告 — 尺寸刻度与资源表

> 目标：在不改代码、不跑新实验的前提下，用 IDA（StarCitizen.exe，ImageBase `0x140000000`）结合 22:02–22:23 那次 `mod.log` / `Game.log`，判定 `ship size ↔ pad size ↔ gateway size` 的真实关系，并确定 P1 顺序分配该用什么字段。

## 1. 测试范围

| 类别 | 范围 |
|---|---|
| IDA 函数 | `sub_1403DA8D0`、`sub_1450B6CF0`、`sub_1451FE3D0`、`sub_144B3B5A0`、`sub_1439CD500`、`sub_140640E80`、`sub_1439BFD20`、`sub_144B38760`、`sub_144B39530`、`sub_143474C60`、`sub_1403D2B20`、`sub_145ED7870`、`sub_145ED7DB0`、`sub_1403B4FA0`、`sub_1403B5070` |
| IDA 字符串 | `LandingPadSize`、`Invalid landing pad size requested...`、`ATC_HangarInstanceFailed_VehicleSizeUnsupported`、`IIM_GetBestInstanceGateway_NoGatewayForSize*` |
| 游戏日志 | `RUN/sc-offline-v0.8.0-rc.2/data/mod.log` 22:02–22:23；`C:\Game\StarCitizen\LIVE\Game.log` 同进程（UTC 14:02–14:23） |
| 游戏数据 | `analysis/gateway_scan.json`、`analysis/gateways.csv`、`analysis/gw2/gw.txt`（Orison `entitycomponentinstancedinteriorgateway.xml` 解析结果） |
| 源码 | `src/hangar_manager.cpp` 的 `PadSizeOf` / `ShipSizeOf` / `CollectPads` / `ResolveHangar` |

未做：未启动游戏、未修改 DLL、未做运行时内存 dump。

## 2. 关键证据

### 2.1 船尺寸来自哪里

`sub_1451FE3D0`（`RequestHangarInstance`）内：

```c
v109[0] = sub_144B3B5A0(a3, v8);        // a3 = IEntityClass*, v8 = request+0x98
v53     = sub_1439CD500(v51);           // v51 = hangar entity id from IIM
if (v53 < v109[0]) -> ATC_HangarInstanceFailed_VehicleSizeUnsupported
```

`sub_144B3B5A0` 两条取值路径：

- 实体的 `IVehicle` 接口 `vtbl+0x898`（2200/8）返回值，非零即尺寸；
- 否则回退到 `(*(qword_149E68B80 + 664))(class)` 返回对象的 `+0x10` DWORD。

实测：`Game.log:3828` 只有一条 `[REQUESTING HANGAR INSTANCE]`，`ANVL_Hornet_F7A_Mk2_Exec_Stealth ... Size: 2`；`mod.log` 里本次进程探测到的尺寸为 2（Hornet/300i）、3（用户所说中型船）、5（用户所说大型船）。**引擎与 mod 调的是同一个尺寸函数**，所以 3/5 不是 mod 误读。

### 2.2 gateway 尺寸来自哪里、怎么选

`sub_1439CD500`（取 hangar 实例支持的最大尺寸）遍历 IIM 的 gateway 节点，读 `*(DWORD*)(node + 0x20)` 取最大值。

`sub_1439BFD20`（`IIM_GetBestInstanceGateway`）在同一字段上：

1. 先找满足 `slot+0x20 >= requiredSize` 的最小尺寸；
2. 再遍历所有 `slot+0x20 >= requiredSize` 的 gateway，用 `sub_140640E80(a, b) { return *a < *b; }` 取最小值；
3. 并列时保留先遍历到的那个；若无匹配，打 `IIM_GetBestInstanceGateway_NoGatewayForSizeFallback` 并回退到最早打开的 gateway。

所以引擎的语义是 **容量 ≥ 需求**，不是严格相等。

Orison 数据（`gateway_scan.json`，21 条）：

| GatewaySize | 数量 | instanceClassGuid |
|---|---:|---|
| 2 | 8 | `5961fe6d-4b5d-435e-813e-f7aef15aa936` |
| 4 | 5 | `4b24adcc-9d06-4697-880f-434cd3077301` |
| 5 | 5 | `f2e4de28-aa00-4670-bfec-7fd995827086` |
| 6 | 3 | `855d0f9d-b9ff-4300-8695-443468bcffcd` |

> 修正旧结论：gateway 的 `instanceClassGuid` **并非全是同一个**，按尺寸分成 4 个 GUID。

XML 字段 `GatewaySize` 就是上面这组值；`sub_1439BFD20` 里 `+0x88` 是 variation，`+0x20` 是 size。

### 2.3 pad 尺寸的正确来源（当前代码读错了）

`sub_1403B5070` / `sub_1403B4FA0` 明确显示：实体头 `entity+0x04` 的 `uint16` 是 **entity kind 枚举（0/1/2/3/4）**，不是尺寸：

```c
switch (*(WORD*)(entity + 4)) { case 1: ...; case 2: ...; case 3: ...; default: return 0; }
```

`sub_1450B6CF0` / `sub_1451FE3D0` 也都用 `+4 == 4` 表示非法、`+4 == 2` 表示普通实体，与 pad 容量无关。

因此 `hangar_manager.cpp:105` 的 `PadSizeOf()` 读 `entity+4` 并当作 2..6 的尺寸，**恒等于读实体类型**。所有 landing pad 实体类型都是 2，于是 6 个 token 全部被读成 size 2。这解释了 22:20 之后连续 5 次 `No pad registered for ship size 5/3 (6 pads registered)`。

真正的容量数据在 landing area 组件的参数对象里：

```c
// sub_1403D2B20(x) { return *(QWORD*)(x + 0x18); }
params = *(uintptr_t*)(area + 0x18);      // area = token[0][0]，landing area 组件
size   = *(uint32_t*)(params + 0x18);     // sub_143474C60
dock   = *(uint32_t*)(params + 0x68);     // sub_145ED7870 的 docking class override
```

`sub_145ED7870` / `sub_145ED7DB0` 在 `params+0x18` 不可用时，才用 `sub_144B38760` 从全局 `LandingPadSize` 表按尺寸 ID（`sub_144B39530` 中 `row+8 == size ID`）计算长宽高。该表入口字符串 `LandingPadSize` 位于 `0x148501778`，查表函数 `sub_144B39530` / `sub_144B38760`，非法 ID 会打 `Invalid landing pad size requested. Size ID '%d' not supported.`

### 2.4 资源表实际只有 6 个 token，且都在同一簇

- `mod.log:23` hook 安装：`pad predicate RVA 0x50B6CF0, request RVA 0x51FE3D0`。
- `mod.log:209–283`：连续 70+ 行 `size 2 from class/vehicle -> pad 0x24ADD0B6C78`，同一个 pad 被反复选中。
- `mod.log:515/525/553/617/630`：`No pad registered for ship size 5/3 (6 pads registered)`。
- `hangar_manager.cpp` 只读 `atc+0x3B8/0x410/0x448` 三个链表（`kLists=3`），最多 64 个 token。22:23 时实际条目 6 个。
- 这 6 个 token 的 size 全被错误地读成 2（见 2.3），不能据此断言"中大 pad 没有注册"。

## 3. 发现的问题

1. **P0 原计划里的 dump 现在不能直接加**：`ResolveHangar` 的 `r.size` 来源是错的，dump 只会再次打印一堆 2，无法区分" pad 未注册"与"刻度错"。必须先换字段。
2. **`PadSizeOf` 实现错误（阻断性）**：`entity+4` 是 entity kind，不是尺寸。当前所有 pad 被当成 size 2，这是"小船能取、中大船一律被拒"的直接原因之一。
3. **严格相等过滤错误**：引擎用 `padCapacity >= shipSize`（`sub_1439BFD20` 的最小满足槽位）。ship size 3 应落到 capacity 4 的 medium pad；`ResolveHangar` 的 `r.size == shipSize` 会让这种船即使注册了 pad 也永远被拒。
4. **尺寸刻度不是"错"而是"需求 vs 容量"**：船侧 2/3/5 是需求，gateway/pad 侧 2/4/5/6 是容量。不需要写 `3→4` 的硬映射，改成"取 ≥ shipSize 的最小尺寸池"即可覆盖。
5. **旧结论需修正**：Orison 的 21 个 gateway 分属 4 个 `instanceClassGuid`，不是全同。
6. **本次日志证据不足**：`Game.log` 只有 1 条 `ATC_RequestingHangarInstance`（Hornet size 2）；size 3/5 只有 mod 侧拒绝日志，没有引擎侧的 `Size: 3/5` 交叉验证。静态上二者调用同一函数，可信；但无法从日志复核具体船名。

## 4. 验证结果

| 检查项 | 结果 |
|---|---|
| ship size 取值函数与字段 | ✅ 已定位：`sub_144B3B5A0`，IVehicle `+0x898` / class `+0x10` |
| gateway size 字段与选点算法 | ✅ 已定位：`slot+0x20`，`sub_1439BFD20` + `sub_140640E80`，语义为「≥ 需求的最小容量」 |
| Orison 按尺寸分组 | ✅ 2:8 / 4:5 / 5:5 / 6:3，4 个 GUID，数据在本地 |
| pad size 当前实现 | ❌ 错误：读的是 entity kind |
| 正确 pad 容量字段 | ✅ 已定位：`landing area 组件 +0x18 → params +0x18`，兜底 `LandingPadSize` 表 |
| "6 个 pad 全 size 2" 的含义 | ✅ 是读取错误导致的假象，不能证明中大 pad 未注册 |
| 运行时 pad dump | ⛔ 未做（需要重新构建并跑游戏） |

## 5. 阻塞项与下一步

**没有硬阻塞**，但 P1 开工前必须先做两件事，否则 P1 的顺序分配仍会建立在错误数据上：

1. 把 `PadSizeOf(padId)` 改成 `PadCapacityOf(areaComponent)`：
   - 优先 `*(DWORD*)(*(QWORD*)(area + 0x18) + 0x18)`；
   - 次选 `*(DWORD*)(*(QWORD*)(area + 0x18) + 0x68)`（docking class override）；
   - 都不合法时才记为 0，并在 dump 中同时打印 `entity kind / capacity / docking`，而不是只打一个 `size`。
2. `ResolveHangar` 的过滤从 `r.size == shipSize` 改成 `r.capacity >= shipSize`，并在同尺寸池内按注册顺序取第一个空闲的。

做完这两点后，P1 的首次实测须确认 dump 形如：

```
pads: 6 [id=0x… kind=2 cap=2 dock=2 state=4, …]
```

若出现 `cap=4/5/6`，说明中大 pad 已注册，P1 即可完成；若 6 个全是 `cap=2` 且 `kind=2`，则说明当前 zone 只注册了 small pad，必须进入 P2（按 gateway 建实例）。

## 6. 对任务清单的更新建议

- P0 第 1 项（加 dump）改为"加 **修正后** 的 dump"，并随 P1 一起实测。
- P0 第 2 项（确认映射）静态结论已得：`需求 2/3/5 ↔ 容量 2/4/5/6`，规则为 `capacity >= demand`。
- P0 第 3 项（gateway 分组）已完成，Orison S8/M5/L5/XL3，4 个 GUID。
- P0 验收项仍保留一次运行时 dump；它现在是 P1 的组成部分，不是 P0 的独立阻塞。
