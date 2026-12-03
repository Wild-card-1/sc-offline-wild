# Q3 补充 / Q2 收口：EntityId 双基址与那 6 字节

> 任务：继续静态追 `sub_1403DA8D0` 的调用方，确认 `EntityFromId` 的返回值到底该加多少才能对上引擎的 `*(payload+0x18)`。
> 约束：纯静态分析，**不构建、不部署、不实测**；每条结论附反编译证据（函数地址 + 关键指令），不接受语义推测。

## 1. 核实方法

IDA / Hex-Rays，StarCitizen.exe 4.10.201.48085（CL 13220821），ImageBase `0x140000000`，当前 IDB `C:\Users\0963\WorkBuddy\spaces\rea\StarCitizen.exe.i64`。

- 全量 `xrefs_to(sub_1403DA8D0)`（1000+ 处，含截断），按"调用后如何使用返回值"分类；
- 对同一 EntityId 在两条路径上做逐指令对照：校验路径（`sub_140327240` / `sub_1403271A0`）与 C++ 对象/params 路径（`sub_1451F2AE0` / `sub_145138710` / `sub_145ED7870` / `sub_143201580`）；
- `sub_143474C60` 全部 8 处调用点逐一反汇编，裁决 `params+0x18` 的刻度语义；
- 对照当前源码 `src/hangar_manager.cpp`。

## 2. 结论：答案是 **+6**

### 2.1 `sub_1403DA8D0` 本体只是实体库虚函数转发

```asm
1403da8d0  mov  rdx, rcx
1403da8d3  xor  r8d, r8d
1403da8d6  mov  rcx, cs:qword_149E68B88
1403da8dd  mov  rax, [rcx]
1403da8e0  jmp  qword ptr [rax+130h]
```

即 `entityDb->vtbl[0x130/8](db, id, 0)`。

### 2.2 它返回的是 payload − 6（身份记录），两条独立校验函数交叉证明

`sub_140327240`（自解码校验）：

```asm
140327259  mov  r10, r9
14032725c  mov  rax, 0FFFFFFFFFFFFh
140327266  and  r10, rax          ; r10 = id & mask = payload
14032728e  lea  rbx, [r10-6]      ; 对象基址 = payload - 6
14032729b  cmp  [rbx+2], r9w      ; generation
1403272b8  cmp  word ptr [rbx+4], 2  ; KIND
```

`sub_1403271A0`（经 `sub_1403DA8D0` 校验）：

```asm
1403271c9  mov  rsi, rbx
1403271cc  and  rsi, rax          ; payload
1403271cf  mov  rcx, rsi
1403271d2  call sub_1403DA8D0
1403271d7  mov  rbp, rax
1403271da  movzx eax, word ptr [rax+4]  ; KIND
1403271f0  cmp  [rbp+2], bx             ; generation
```

两个函数校验同一 EntityId 的同一 `+2`/`+4` 字段，因此：

**`sub_1403DA8D0(payload) == payload − 6`**，该地址只有 6 字节身份头（generation `+2`、KIND `+4`）。

### 2.3 引擎的 C++ 对象与 params 链用的是 payload 本身

`sub_1451F2AE0`（RegisterLandingArea）对 payload 直接做虚调用：

```asm
1451f2b4b  mov  r14, [var_650]     ; EntityId
1451f2b54  and  r14, r12           ; payload
1451f2b57  mov  rax, [r14]         ; vtable <- [payload]
1451f2b5a  mov  r15, [rax+390h]    ; vtbl+390
1451f2ba7  call r15                ; 查 LandingArea 组件
```

`sub_1451F2AE0@0x1451f2d81` / `sub_143201580@0x143201b2d` 同样：`mov rax,[id&mask]; call [rax+78h]` / `mov rax,[rcx]; call [rax+20h]`（GetClass）。

`sub_145ED7870` 在同一函数里对同一个 `+0x3C8` EntityId 同时走了两条路径：

```asm
1451f2...（校验）  lea rcx,[rdi+3C8h]; call sub_1403271A0   ; 用 sub_1403DA8D0 解码 -> payload-6
145ed7bb3         mov  rcx, [rdi+3C8h]
145ed7bc4         and  rcx, rbx        ; payload
145ed7bc7         call sub_143474C60   ; 直接把 payload 当对象基址
```

而 `sub_143474C60` / `sub_1403D2B20` 分别是：

```asm
143474c60  sub  rsp, 28h
143474c64  call sub_1403D2B20
143474c69  mov  eax, [rax+18h]
143474c70  retn

1403d2b20  mov  rax, [rcx+18h]
1403d2b24  retn
```

合成：`sub_143474C60(payload) = *(*(payload + 0x18) + 0x18)`。

`sub_145138710@0x14513887b–0x145138889` 也把 payload 交给 `sub_145EBE920`（`mov rax,[rcx+3C8h]`），进一步确认 payload 是对象基址。

### 2.4 裁决

| 用途 | 基址 | 证据 |
|---|---|---|
| generation / KIND 校验 | `EntityFromId(id)` = `payload − 6` | `sub_140327240`、`sub_1403271A0`、`sub_1450B6CF0` |
| vtable / 组件查询 / params / 容量 | `payload` = `EntityFromId(id) + 6` | `sub_1451F2AE0`、`sub_143201580`、`sub_145ED7870`、`sub_143474C60` |

**`EntityFromId` 的返回值必须 `+6` 才对得上引擎的 `*(payload+0x18)`。那 6 字节是身份记录头，不是"碰巧同址"。**

当前 mod 把 `EntityFromId(padId)` 直接当对象读 `+0x18`，实际读的是 `record+0x18 = payload+0x12`，比引擎的 `payload+0x18` 左移 6 字节，取到错误的 params 指针 —— 这是大船读不到正确容量的根因之一。

## 3. `params+0x18` 的刻度定义（Q3.1 全量 xref 枚举）

`sub_143474C60` 的 8 处 code xref 及消费方式：

| 地址 | 函数 | 消费方式 |
|---|---|---|
| `0x144117521` | `sub_144117480` | `v7 = f(v4)-1; if (v7==0)` → 判 **1** |
| `0x144aae3e2` | `sub_144AAE2C0` | `v19=f(v16); if (v19>=0)` → 有符号 |
| `0x144b06033/3e/52/5d/21f` | `sub_144B05DB0` | 相等/大小比较（排序） |
| `0x144b62e8e` | `sub_144B62AA0` | `cmp eax, 2` |
| `0x144c23a44` | `sub_144C239A0` | `f(v12)==1` → 判 **1** |
| `0x144c3532e` | `sub_144C352B0` | `cmp eax, 1` |
| `0x144c56e60` | `sub_144C56D90` | `f(v17)!=0` |
| `0x144c59a4c` | `sub_144C59970` | `f(v9)==0` 决定 kiosk 分支 → 判 **0** |
| `0x145ed7bc7` | `sub_145ED7870` | `v35>0 && v35!=[rsi]` → hangar size override |

裁决：值域明确含 **0 和 1**，是通用 size/index 刻度，不是 mod 假定的 `[2,6]`。**`[2,6]` 白名单应整体废除，`1→0` 归一为 bug。** 船侧需求 2/3/5（`sub_144B3B5A0`）是另一套刻度，`capacity >= shipSize` 的比较保留。

## 4. `+0x3C` 字段语义（Q3.3）

- 扫描 `0x145E0000–0x145F0000` 全部 `[reg+3Ch]`：**0 处匹配**。
- landing area 实际消费字段（`sub_145ED7870`）：`+0x18`、`+0x1C`、`+0x30`、`+0x5C/5D`、`+0x68`、`+0x6C/6D`；`0x145ed7b1f: cmp [rax+68h],0` / `jge` 是 docking override，与容量链无关。

裁决：**mod 不读 `+0x3C`**，理由：无任何引擎调用链消费该偏移；旧报告 Q3 第 11 行把 `sub_145ED7DB0` 的 `+0x3C` 写成"相邻字段"保留为历史记录，不参与容量判定。

## 5. 是否已改（源码态，未构建未部署）

`src/hangar_manager.cpp`：

1. 新增 `kRecordToObject = 6` 与 `EntityObjectFromId()`，容量链改用它取 payload 对象基址；`AreaTypeOf` 仍用 `EntityFromId`（KIND 在身份记录 `+4`）。
2. 删除 `kParamsDockOff`（`params+0x68`）及 `PadCapacityOf` 内整个 dock 兜底通道。
3. `PadCapacityOf` 改三态：新增 `enum class CapState { Fail, Zero, Valid }` 与 `ReadPadCapacity(padId, outCap)`：
   - `Fail`：padId 为 0 / 解析器返回 0 / params 解引用失败 / params 指针为 0；
   - `Zero`：成功读到 `cap == 0`（合法空，非哨兵）；
   - `Valid`：成功读到任意非 0 值（**含 1 与 >6，不再归一**）。
   - `PadCapacityOf()` 仅 `Valid` 返回实际值，其余返回 0。
4. 更新相关注释（含 Q2 的 `+6` 结论）。

Q4 可直接按三态分流：`Fail` → 实体库未就绪，放行/重试；`Zero` → 确认空；`Valid` → `cap >= shipSize`。

## 6. 发现但未改（另行验收）

- `ClassFromEntity()` 仍用 `EntityFromId` 的返回值读 vtable（`mov rax,[entity]; call [rax+20h]`）。按 `sub_143201580@0x143201b2d` 证据，GetClass 同样应吃 payload，即这里也差 6 字节。属同一根因但影响的是船尺寸三级兜底路径，本次未改，留单独验收。
- Q2 附加收口条件（上一轮已答，此处归档）：`sub_145EBE920` 读出的是**同类型合法 EntityId**，引擎用 `sub_1403271A0 → sub_1403DA8D0` 解码后校验 kind/type；`sub_1403271A0` 全程无地址相等比较，故"解码后与组件对象指针同一"不成立。payload 与对象基址差 6，`*(payload+0x3C8)` 实为对象 `+0x3CE`。旧 `docs/q2-token-area-component.md` 2.5 节已勘误。

## 7. 验收判据

- [x] `sub_1403DA8D0` 本体反汇编：5 条指令，vtbl+0x130 转发。
- [x] `payload−6` 双路径证明：`sub_140327240@0x14032728e` 与 `sub_1403271A0@0x1403271d2` 对同一 `+2`/`+4` 字段。
- [x] payload 作为对象基址证明：`sub_1451F2AE0@0x1451f2b57`、`sub_143201580@0x143201b2d`、`sub_145ED7870@0x145ed7bc7`、`sub_145138710@0x145138889`。
- [x] `*(payload+0x18)` 链证明：`sub_143474C60@0x143474c64` + `sub_1403D2B20@0x1403d2b20`。
- [x] `params+0x18` 值域含 0/1，废除 `[2,6]` 白名单；`+0x3C` 不读并记录理由。
- [x] 源码改动落地：+6 基址、三态返回、删 `params+0x68` 兜底。
- [ ] **按用户要求本次不编译、不部署、不实测**。RUN 目录仍为 Q2 版 DLL `ecbccada…`；当前改动为源码态，进游戏实测看到的仍是旧行为。
