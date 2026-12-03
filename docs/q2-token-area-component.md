# Q2 验收：token+0x00 的语义钉死

标准：核实方法 → 结论（附反编译证据）→ 是否已改 → 验收判据。本条为静态核实，未加运行时 dump、未改 hook 地址、未改分配策略。

## 1. 核实方法

IDA（StarCitizen.exe 4.10.201.48085 / CL 13220821，ImageBase `0x140000000`），Hex-Rays 片段，跨 4 条独立链条交叉验证：

1. **写入端**：`sub_1451F2AE0` = `CSCAirTrafficControllerDataManager::RegisterLandingArea(EntityId,EntityId,EntityId)`，看 token 首字段由哪个 id 赋值、token 如何入 `atc+0x3B8`。
2. **读取端**：`sub_1450D2FB0`（ChangeTokenState）、`sub_1403A01C0`、`sub_1450B6CF0`（FindValidToken predicate），看 token 首字段怎样被解析与校验。
3. **容量链**：`sub_145138710` → `sub_143474C60` → `sub_1403D2B20`，看最终读 `+0x18/+0x68` 的对象是从哪来的。
4. **编码规则**：`sub_140327240`（is-landing-area）与 `sub_1403DA8D0` 对同一个 EntityId 的解引用方式是否一致。

## 2. 结论（带证据）

### 2.1 RegisterLandingArea 先把传入的 entity 换成 LandingArea **组件 id**，再写进 token+0x00

`sub_1451F2AE0` 开头（`v171` = 传入的第一个 `EntityId`）：

```c
if ( (unsigned __int8)sub_140327240(&v171) != 0 ) {
    v9 = v171 & 0xFFFFFFFFFFFFLL;
    v10 = *(__int64 (__fastcall **)(__int64, int **, unsigned __int64 *))(*(_QWORD *)v9 + 912LL);
    v11 = word_149C6ACE4;                      // "LandingArea" 组件 type id
    RegisterLandin_9 = *(_QWORD *)v10(v9, &out, &v11);   // 查组件 -> 组件 EntityId
    ...
    v14 = sub_1403DA8D0(RegisterLandin_9 & 0xFFFFFFFFFFFFLL);
    n2  = *(_WORD *)(v14 + 4);                 // KIND 校验 (==2)
    ...
    RegisterLandin_6 = RegisterLandin_9;       // 保留组件 id，不是 v171
}
```

token 构造与入池（同函数）：

```c
v204[0] = RegisterLandin_6;                    // token 首字段 = 组件 EntityId
...
v118 = sub_1402B8B60(168);                     // token 对象
...
sub_145025190(v118 + 16, v204);                // 拷入 token
v177[0] = v119 + 4;  v177[1] = v119;           // 16 字节引用，(token ptr, control block)
sub_14047E830(a1 + 119, v177);                 // a1+119 == a1+0x3B8 == landing token 列表
```

`RegisterLandin_9` 与 `v171` 是两个不同的 EntityId：前者来自 vtbl+912 的组件查询，后者只是查询的输入。**不存在"把 hangar entity id 当组件 id 用"的碰巧同址。**

### 2.2 引擎读取端一律把 token+0x00 当 EntityId 先解析，再读 KIND

`sub_1450B6CF0`（本 mod 已 hook 的逐 pad 判据）：

```c
v4 = **a2;                                  // token 首字段
v5 = sub_1403DA8D0(v4 & 0xFFFFFFFFFFFFLL);  // 解析成对象
n4 = *(_WORD *)(v5 + 4);                    // KIND
if (n4 == 4 || *(_WORD *)(v5 + 2) != (HIWORD(v4) & 0xFFF)) return 1;
```

`sub_1403A01C0`（ChangeTokenState 在 `0x1450D2FB0` 内的有效性检查）：

```c
v1 = *a1;                                   // a1 = &token[0]
v3 = sub_1403DA8D0(v1 & 0xFFFFFFFFFFFFLL);  // 同样的解析
n4 = *(_WORD *)(v3 + 4);
if (n4 == 4 || *(_WORD *)(v3 + 2) != (HIWORD(v1) & 0xFFF)) return false;
```

`sub_145138710`（RegisterLandingArea / 引擎取 area 组件对象）先把 token 引用里的 id 解析、再经 vtbl+912("LandingArea") 拿组件 id，最后用 `sub_145EBE920` 从组件对象读出关联实体 id：

```c
v6 = **a3;                                  // token 首字段
v7 = sub_1403DA8D0(v6 & 0xFFFFFFFFFFFFLL);  // 解析
n2 = *(_WORD *)(v7 + 4);
v9 = *(_QWORD *)((v6 & 0xFFFFFFFFFFFFLL) + 8);
if (sub_140327240(&v18)) {
    v11 = *(__int64(__fastcall**)(...))(*(_QWORD*)v18 + 912);   // LandingArea 组件
    v13 = *(_QWORD*)v11(v10, v19, &v20);    // 组件 EntityId
    v14 = sub_1403DA8D0(v13 & 0xFFFFFFFFFFFFLL);
    n4 = *(_WORD *)(v14 + 4);               // KIND 校验
    if (...) v3 = *(_QWORD *)sub_145EBE920(v13 & 0xFFFFFFFFFFFFLL, &v21);
}
*a2 = v3;                                   // = 组件对象 +0x3C8 处的关联实体 id
```

> **勘误（本次补证）**：上一版报告把 `*sub_145EBE920(componentId)` 描述成"把组件 EntityId 变成组件对象指针"，这是错的。反汇编（`0x145EBE920`）只有 4 条指令：
> ```asm
> 145ebe920  mov rax, [rcx+3C8h]
> 145ebe927  mov [rdx], rax
> 145ebe92a  mov rax, rdx
> 145ebe92d  retn
> ```
> 它是 `void(out = *(QWORD*)(obj+0x3C8))`：从**已经是对象指针**的入参里读 +0x3C8 的 EntityId 字段。它不查实体库、不做 id→对象解析；解析只由 `sub_1403DA8D0` 完成。详见新增的 2.5 节等价性证明。

### 2.3 解引用对象与实体 id 的关系是**固定编码**，不是地址碰巧相同

`sub_140327240` 对同一个 EntityId 的直接解码：

```c
v3 = v1 & 0xFFFFFFFFFFFFLL;                 // 清掉高 16 位 generation/flags
v7 = v3 - 6;                                // 对象地址 = 低 48 位 - 6
if (*(_WORD *)(v7 + 2) != (v4 & 0xFFF)) return false;   // generation
return *(_WORD *)(v7 + 4) == 2 && ... ;     // KIND == landing area
```

而 `sub_1403DA8D0(id)` 只是 `qword_149E68B88->vtbl[38](mgr, id, 0)` 的实体库查询。把它与 `sub_1450B6CF0` / `sub_1403A01C0` 并列看，**两者对 `id & 0xFFFFFFFFFFFF` 得到的 `entity+2 / entity+4` 判据逐字节一致**，即查询结果就是 `id & 0xFFFFFFFFFFFF - 6` 处的对象。这是工程明确的指针编码约定（`EntityId = objectAddress + 6 | generation<<48`），不是两个不同对象恰好落在同一地址。

### 2.4 容量字段正是从该组件对象读取，当前 mod 的读法与引擎逐字段一致

```c
// sub_1403D2B20
__int64 __fastcall sub_1403D2B20(__int64 a1) { return *(_QWORD *)(a1 + 24); }

// sub_143474C60
return *(unsigned int *)(sub_1403D2B20(a1) + 24);     // [area+0x18] -> params -> +0x18

// sub_145ED7870 (docking class override)
*(_DWORD *)(_RDI + 524) = *(_DWORD *)(sub_1403D2B20(_RDI) + 104);  // params+0x68
```

当前 `hangar_manager.cpp::PadCapacityOf()`：

```cpp
const uintptr_t area   = EntityFromId(padId);          // sub_1403DA8D0(id & mask)
const uintptr_t params = Rd<uintptr_t>(area + 0x18);   // sub_1403D2B20
const unsigned  cap    = Rd<uint32_t>(params + 0x18);  // sub_143474C60
```

**结论：token+0x00 存的是 LandingArea 组件的指针编码 EntityId；解引用对象是 LandingArea 组件对象；mod 现有 `EntityFromId → +0x18 → params+0x18` 的读法就是引擎同一条链，不需要改成"直接把 token 首字段当指针"或"按 hangar entity id 读"。**

### 2.5 `sub_145EBE920` 与 `sub_1403DA8D0` 的等价性（同一对象的两种操作，不是两种解析）

用户附加条件：补等价性证明。逐条反汇编后结论是——**二者并不互为"解析器"，而是操作同一个 LandingArea 组件实体的两种不同原语**；把它们当成"两条独立的 id→对象解析路径"去比较本身就是错误前提。证明如下。

**(a) `sub_1403DA8D0` = EntityId → 对象指针（唯一的解析入口）**

```c
__int64 __fastcall sub_1403DA8D0(__int64 a1) {
  return (*(__int64 (__fastcall **)(_QWORD, __int64, _QWORD))(*(_QWORD *)qword_149E68B88 + 304LL))(
           qword_149E68B88, a1, 0);
}
```
引擎所有校验函数（`sub_140327240` / `sub_1403271A0` / `sub_1403A01C0` / `sub_1450B6CF0` / `sub_145138710` / ChangeTokenState）都先走它。传参一律是 `id & 0xFFFFFFFFFFFF`。

**(b) `sub_145EBE920` = 对象指针 + 0x3C8 → 关联实体 id（纯字段读取，无解析）**

反汇编全长 4 条指令，见 2.2 勘误。它不做任何 `sub_1403DA8D0` 调用（`xrefs_to(0x1403DA8D0)` 的 80 条调用点中，11 个 `sub_145EBE920` 调用者均非解析函数角色），参数是**已经解析好的对象指针**：

- `sub_1451F2AE0:0x1451f2f92`：`v46 = sub_145EBE920(v13, &v221)`，`v13` 来自 `RegisterLandin_9 & mask`；随后 `sub_1403271A0(v46)`（is-docking-tube 校验）—— **先 `sub_1403DA8D0(v13)→v14` 校验 KIND，再 `sub_145EBE920(v13)` 取字段**，二者入参同为组件 id 编码。
- `sub_145138710:0x145138889`：`v3 = *(_QWORD *)sub_145EBE920(v13 & mask, &v21)`，同一 pattern。

**(c) 等价性的严格表述：同一个 id 编码值，一条经库解析取对象，一条按 `-6` 规则直接当对象用**

`sub_140327240` 反汇编证实 `rbx = (id & 0xFFFFFFFFFFFF) - 6`，随后 `cmp [rbx+2], generation`、`cmp [rbx+4], 2`（KIND）。这就是 id 的指针编码规则：

```
objectPtr = (EntityId & 0xFFFFFFFFFFFF) - 6
```

代入两处调用：
- `sub_1403DA8D0(id & mask)` 经实体库 vtbl+304 返回的对象，在 `sub_1450B6CF0` / `sub_1403A01C0` 中读 `+2 / +4` 得到同样的 generation / KIND ⇒ **返回值 = `(id & mask) - 6` = objectPtr**。
- `sub_145EBE920(id & mask, out)` 写入 `out = *(QWORD*)((id & mask) - 6 + 0x3C8)`（Hex-Rays 省掉 `-6` 的字面量是因为它把 `id & mask` 直接记作对象基址），即**从同一个 objectPtr 读 +0x3C8 字段**。

所以：

| 函数 | 输入 | 动作 | 输出 |
|---|---|---|---|
| `sub_1403DA8D0` | 组件 EntityId | 实体库查询 | **LandingArea 组件对象指针** = `(id&mask)-6` |
| `sub_145EBE920` | 同一个组件 EntityId 编码 | 从 `(id&mask)-6` 读 `+0x3C8` | 关联实体 id（docking tube/port） |

**二者锚定同一对象地址 `(id&mask)-6`：前者返回该对象的指针，后者读该对象内部字段。不是"碰巧同址"，也不存在第二个解析实现。** 这正好补上了 Q2 原报告"移交"里未展开的那一环。

**(d) 与 mod 的关系**：mod 的 `EntityFromId(padId)` 调用 `sub_1403DA8D0(id & mask)`，走的是 (a)；引擎在 `RegisterLandingArea` / `FindValidToken` / `ChangeTokenState` 走的也是 (a)。`sub_145EBE920` 是引擎在拿到组件对象**之后**才调用的字段访问，mod 不需要复制它——mod 只关容量（params+0x18），不关 +0x3C8 的关联实体。

## 3. 是否已改

- **逻辑：未改。** 现有实现已与引擎一致；Q2 是语义核实项，不能为了"有改动"而引入错误。
- **源码：已把结论固化进注释。** `src/hangar_manager.cpp`：
  - token 布局注释改为 `+0x00 LandingArea COMPONENT EntityId (pointer-encoded; NOT the hangar entity id and NOT a raw object pointer)`，并写入 `sub_1451F2AE0` 的 vtbl+912 查询与 `sub_14047E830(a1+119,..)` 入池证据；
  - `PadCapacityOf()` 前补 `sub_140327240` 的 `(id & 0xFFFFFFFFFFFF) - 6` 编码规则与 `sub_145138710 → sub_143474C60` 的调用链，明确"不是碰巧同址"。
- 未加 detour、未加 dump、未改尺寸/分配/释放逻辑，hook 地址与开关不变。

## 4. 验收判据

**静态（本次已满足）**
- [x] 写入端证明：token+0x00 = `RegisterLandin_9` = 经 vtbl+912("LandingArea") 查到的组件 EntityId，且 `v204[0]` 在 `sub_14047E830(a1+119,..)` 之前赋值。
- [x] 读取端证明：三处（`sub_1450B6CF0` / `sub_1403A01C0` / `sub_145138710`）均先 `sub_1403DA8D0` 再读 `entity+2/+4`，没有一处把 token 首字段裸当指针。
- [x] 编码规则证明：`sub_140327240` 反汇编 `lea rbx,[r10-6]`，`cmp [rbx+2],generation` / `cmp [rbx+4],2`，与 `sub_1403DA8D0` 的解析结果在 `+2/+4` 上一致，排除"碰巧同址"。
- [x] **等价性证明（附加条件）**：`sub_145EBE920` 4 条指令，纯 `[obj+0x3C8]` 字段读取，不是第二解析器；它与 `sub_1403DA8D0` 锚定同一对象地址 `(id&mask)-6`——前者返回该对象指针，后者读该对象字段。两个调用点 `sub_1451F2AE0:0x1451f2f92`、`sub_145138710:0x145138889` 均实证。
- [x] 容量链证明：`sub_143474C60 = [ [area+0x18] + 0x18]`，area 来自 `sub_1403DA8D0(token+0x00 & mask)` 即 LandingArea 组件对象；mod 的 `PadCapacityOf` 与之一一对应。`sub_145138710` 返回的 +0x3C8 关联实体 id 属 docking 流程，不在容量链上。

**构建（本次已执行）**
- 完整构建 `cmake --build _build_nm --target dinput8` → `[100%] Built target dinput8`（仅既有第三方 C4819 警告）。
- Q2 版 DLL sha256 `ecbccada0ce0f1d0e1705febf4b001510d87204ec4db8c7768e4afeba0f0327d`（5,044,224 B），已部署到 RUN；Q1 版备份 `dinput8.dll.bak-20261202-preQ2`（`abbf4ac3…`）。
- 二进制对比：新旧 DLL **仅 4 字节不同**（offset 305/306 与 4363717/4363718，均为 PE 头/调试目录的时间戳），代码段逐字节一致 —— 符合"仅改注释、无逻辑变化"的预期。

**进游戏实测（并入 Q1 的验收）**
- 日志中 `[HangarMgr] ATC tokens: N landing pads, M docking, K unreadable` 应随本语义稳定；若出现 `landing pads` 为 0 且 `unreadable` 为 0，应能读到大 pad 容量而不是全 2。
- 本条不产生独立运行时判据；Q2 失败的唯一静态反例是找到一个把 token+0x00 直接当裸指针或当 hangar entity id 使用的引擎调用点——本次跨 4 条链条未发现。

## 5. 未闭环 / 移交

- Q3 将处理"解引用成功但读出 0 是否当哨兵"的问题；Q2 只钉死对象身份，不改 0 值语义。
- `sub_145EBE920` 一项已按附加条件补齐（2.5 节），原"未展开"表述作废。真实结论：它不解析 id，只是读取组件对象 +0x3C8 的关联实体 id；与 `sub_1403DA8D0` 共享同一对象基址 `(id&mask)-6`。mod 不读 +0x3C8，无需复制此步。
