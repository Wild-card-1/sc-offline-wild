# Q1 验收：landing pad 与 docking port 分流

标准：核实方法 → 结论（附反编译/代码证据）→ 是否已改 → 验收判据。禁止运行时 pad dump（本改动只有聚合计数日志）。

## 1. 核实方法

IDA 静态反编译（4.10.201.48085 / CL 13220821，ImageBase 0x140000000），全部为 Hex-Rays 片段：

- `sub_14318AAD0`（"LandingPad object is neither a landing pad or a docking tube" 的唯一引用者）
- `sub_140327240` / `sub_1403271A0`（引擎的 is-landing-area / is-docking-tube 校验）
- `sub_1450B6CF0`（FindValidToken 的逐 token 判据，本 mod 已 detour 的地址）
- `sub_14516EF00`（IterateLandingEntities，flag 位 1/2/4 遍历三条 token 列表）
- `sub_1451F2AE0`（RegisterLandingArea，token 入池点）
- `sub_1450D2FB0`（ChangeTokenState，确认 token+0x00 的 area 对象）

## 2. 结论（带证据）

### 2.1 引擎确有两种实体，判据是 entity KIND

`sub_14318AAD0` 先按组件 type id `word_149C6ACE4`（= "LandingArea"）查组件，命中则把实体按 landing 处理；查不到再按 `word_149C6ACE8`（= "SCItemDockingTube"）查，命中置标志 1（docking）；两者都没有就打印：

```
sub_14318AAD0:
  ... "LandingArea" -> sub_140327240(...) -> *(_DWORD *)(_R12 + 112) = 0;   // landing pad
  ... "SCItemDockingTube" -> sub_1403271A0(...) -> *(_DWORD *)(_R12 + 112) = 1;  // docking tube
  sub_1406900A0(..., "LandingPad object is neither a landing pad or a docking tube, cannot land there.")
```

`sub_140327240`（is-landing-area）的最后判据：

```
return *(_WORD *)(v7 + 4) == 2 && v8 != 0 || sub_1403B5070(a1) != 0;   // entity+4 == 2
```

`sub_1403271A0`（docking-tube 校验）与 `sub_1450B6CF0`（逐 token 判据）一致地用 KIND：

```
n4 = *(_WORD *)(v3 + 4);
if (n4 == 4 || *(_WORD *)(v3 + 2) != (HIWORD(v1) & 0xFFF)) return false;
if (n4 != 2 || *(_QWORD *)NtCurrentTeb_w() != 0) return sub_140339650(...) != 0;
return true;
```

`sub_1450B6CF0`（本 mod 已 hook 的 pad predicate）：

```
n4 = *(_WORD *)(v5 + 4);
if (n4 == 4 || gen mismatch) return 1;   // KIND 4 直接拒绝
if ((n4 != 2 || TEB != 0) && !sub_1403B4FA0(...)) return 1;
```

**结论：KIND 2 = landing area（机库停机坪）；KIND 4 及非 2 的 kind = 非 landing（docking tube/port 等），必须排除出 pad 池。** 这是引擎自身的判据，不是推测。

### 2.2 token+0x00 是 area 组件 id，三类 token 共用一套结构

`sub_1450D2FB0`：`v30 = *v5`（token 的第一个 qword = area id），随后 `sub_1403DA8D0(v30 & mask)` 解析、`sub_140327240` 校验——与上面同一条链。`sub_1451F2AE0`（RegisterLandingArea）在 `0x1451F3C33` 把新 token 加入 `[r13+0x3B8]`（list 0），入池前用 "LandingArea" type id + KIND 校验。`sub_14516EF00` 用 flag 位 1/2/4 分别遍历 `+0x3B8 / +0x410 / +0x448` 三条列表。

**结论：三条列表是 token 的物理分组，但列表归属不等于实体类型；可靠判据是 KIND，不是"在哪个列表"。** 因此分流用 KIND，而不是只遍历 list 0。

### 2.3 文档推论核实

文档"6 个 token 全 capacity=2 → 当前 zone 只注册小 pad"的判断前提（所有 token 都是 landing pad）不成立：`CollectPads` 原先确实把 docking token 也读成 pad 并计入 unclassified，污染 best 判定。Q1 修正后，docking token 被排除，不再参与容量比较，也不会被"容量已满"误拒。

## 3. 是否已改

已改，单一文件 `src/hangar_manager.cpp`：

- 新增 `enum class AreaType { Unknown, Landing, Docking }` 与 `AreaTypeOf(areaId)`：`EntityFromId` → `entity+4` KIND，`==2` 判 Landing，其余非空实体判 Docking，解析失败判 Unknown（给 Q4 区分"未 stream in"）。
- `PadRef` 增 `type` 字段；新增 `PadCounts { landing, docking, unknown }`。
- `CollectPads(atc, out, cap, counts)`：**只把 Landing 写入 out（pad 池）**，Docking 只计数不入池，Unknown 只计数。
- 两处调用点（ChoosePad / GateAny）传入 counts；ChoosePad 增加一条聚合日志：
  `[HangarMgr] ATC tokens: %d landing pads, %d docking, %d unreadable (size %d)`。
- 无逐 pad dump；无新增 detour；hook 地址未变。

## 4. 验收判据

**静态/构建（已完成）**
- `/W4` 编译 hangar_manager.cpp 零警告；`cmake --build _build_nm --target dinput8` → `[100%] Built target dinput8`（仅既有第三方 C4819）。
- DLL 内三条新日志字符串各 1 处；sha256 `abbf4ac3cd4b5fbc22d32c4b06c29f5929e6d240e99b46043ff0ce107be93fc0`；旧版备份 `dinput8.dll.bak-20261202-preQ1`。

**进游戏实测（待用户执行）**
- 每次取船，mod.log 出现 `[HangarMgr] ATC tokens: <N> landing pads, <M> docking, <K> unreadable`。
- 若 M>0：docking token 不给船分配，不出现"容量已满"误拒；大船请求不再进入 landing pad 容量比较。
- 中小船仍按容量池分配，`[HangarMgr] size N -> capacity M -> pad` 行为不变。
- 若 K>0 且 N==0：不拒绝（放行给 game），符合 Q4 方向（本条 Q1 只做分类，不改放行逻辑）。

## 5. 未闭环 / 移交

- Q1 只做"实体分流"，未实现 docking tube 的对接实例流程（Q6 范围）。
- KIND 4 与 docking 的精确一一对应未逐一实测（当前日志环境只出现 1 条 requestType[3] 运行时记录）；判据依据引擎 `sub_140327240`/`sub_1403271A0`/`sub_1450B6CF0` 三处一致用 KIND==2，可靠性来自源码而非本次实测。
- dock 数量、unreadable 数量的实际值需靠上面那条聚合日志确认（这正是允许的聚合计数，不是 dump）。
