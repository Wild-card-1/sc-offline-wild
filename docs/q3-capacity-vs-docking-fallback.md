# Q3 验收：容量 vs docking class 兜底（0 值语义）

> 后续补充（2026-12-03）：本报告的 0 值语义结论成立，但 §3 的实现已被 `docs/q3-entityid-layout.md` 取代 —— 新增证据证明容量链的 C++ 对象基址是 `EntityFromId + 6`，`params+0x18` 值域含 0/1（废除 `[2,6]` 白名单），`params+0x68` 兜底通道已整体删除，`PadCapacityOf` 已改三态。以补充报告为准。

标准：核实方法 → 结论（附反编译证据）→ 是否已改 → 验收判据。本条按要求**不编译、不部署**、不加运行时 dump。

## 1. 核实方法

IDA（StarCitizen.exe 4.10.201.48085 / CL 13220821），Hex-Rays + 反汇编：

- `sub_143474C60` — 容量主读（params+0x18）
- `sub_145ED7870` — docking class override + 兜底判定（params+0x68）
- `sub_145ED7DB0` — 同一模型在相邻状态字段上的复现（params+0x3C）
- `sub_144B38760` / `sub_144B39530` — 全局 `LandingPadSize` 表兜底与查表函数
- 现状源码 `src/hangar_manager.cpp::PadCapacityOf()`

## 2. 结论（带证据）

### 2.1 引擎的 0 值语义：signed `>= 0` 为合法，`< 0` 才走兜底

`sub_145ED7870`（docking class override）：

```c
if ( *(int *)(sub_1403D2B20(_RDI) + 104) >= 0 )   // params+0x68, SIGNED int
{
    v34 = *(_DWORD *)(sub_1403D2B20(_RDI) + 104);
    *(_DWORD *)(_RDI + 528) = v34;
    *(_DWORD *)(_RDI + 524) = v34;                // 0 被当成合法值直接写入
}
else                                              // 只有负数
{
    sub_144B38760(..., (int *)(_RDI + 524), (unsigned int *)(_RDI + 528), v31);  // 全局表兜底
}
```

`sub_145ED7DB0`（相邻的三个 float/size 字段）复现同一模型：

```c
if ( *(int *)(sub_1403D2B20(a1) + 60) >= 0 )      // params+0x3C, SIGNED int
{
    result = sub_1403D2B20(a1);
    v26 = *(_DWORD *)(result + 60);
    *(_DWORD *)(a1 + 680) = v26;
    *(_DWORD *)(a1 + 676) = v26;                  // 0 直接采纳
}
else
{
    sub_144B38760(a1 + 652, (int *)(a1 + 676), (unsigned int *)(a1 + 680), 0);
}
```

**两处独立代码一致：引擎用有符号 `>= 0` 判合法，0 是有效值，只有负值才触发全局表兜底。**

### 2.2 容量主读是独立字段，不做 0 哨兵判断

```c
// sub_143474C60
return *(unsigned int *)(sub_1403D2B20(a1) + 24);   // [params+0x18]，原样返回
```

引擎对 params+0x18 **没有** "0 视为不可读" 的判断；读出 0 就是 0。`sub_144B38760` 的兜底是在 params+0x68 / +0x3C 为负时才调用，与 +0x18 的 0 无关。

### 2.3 现状代码的缺陷

改动前 `PadCapacityOf()`：

```cpp
const unsigned cap = Rd<uint32_t>(params + kParamsCapOff);  // params+0x18
if (cap >= 2 && cap <= 6) return cap;
const int dock = static_cast<int>(Rd<uint32_t>(params + kParamsDockOff));  // params+0x68
if (dock >= 2 && dock <= 6) return static_cast<unsigned>(dock);
return 0;
```

两个问题：
1. **0 被当哨兵**：`cap == 0` 不满足 `>= 2`，于是 fall through 去读 dock；把"合法空"误判为"主读失败"，正是 Q3 要禁止的。
2. **兜底判据错位**：用 `cap` 的**值**是否合法来决定是否读 dock，而不是用**指针解引用是否失败**。引擎里兜底由 `< 0` 触发，与 +0x18 的取值是两条独立分支。

## 3. 是否已改

已改，单一文件 `src/hangar_manager.cpp::PadCapacityOf()`，逻辑重构为两层 `__try`：

```cpp
const uintptr_t params = Rd<uintptr_t>(area + kAreaParamsOff);
if (!params) return 0;

// 主读：成功即采纳；0 = 合法空。1 / >6 非合法刻度 -> 归一为 0，不消耗兜底。
__try {
    const unsigned cap = Rd<uint32_t>(params + kParamsCapOff);
    return (cap == 0 || (cap >= 2 && cap <= 6)) ? cap : 0;
} __except (EXCEPTION_EXECUTE_HANDLER) {
    // 只有真正的指针解引用失败才走 docking class 兜底
    __try {
        const int dock = static_cast<int>(Rd<uint32_t>(params + kParamsDockOff));
        return (dock >= 0 && dock <= 6) ? static_cast<unsigned>(dock) : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}
```

要点：
- `cap == 0` 直接返回 0，**不再** fall through 到 dock —— 0 按合法空处理。
- dock 兜底只在内层 `__try` 捕获到解引用异常时触发；合法值路径永不进入兜底。
- dock 判据由 `>= 2 && <= 6` 改为引擎的 signed `>= 0`（保留 `<= 6` 上界防止越界值污染），负值是唯一的"不可用"标记。
- 外层 `EntityFromId` / `params` 的 `__try` 保持不变；hook 地址、开关、分配/释放逻辑、换船删除状态均未动。

## 4. 验收判据

**静态（本次已满足）**

- [x] 0 值语义证明：`sub_143474C60` 原样返回 params+0x18，无 0 检查；`sub_145ED7870`/`sub_145ED7DB0` 两处 signed `>= 0`，0 合法、负值兜底。
- [x] 代码证明：cap 主读独占一个 `__try`，`cap == 0` 走 `return cap` 分支，`goto/ fall-through` 路径已切断。
- [x] 兜底隔离证明：dock 读取只会由内层 `__except` 进入，不存在值触发的兜底。
- [x] 判据对齐证明：dock 用 `int` 接收并按 `>= 0` 判断，与引擎一致。

**构建/部署（按用户要求本次跳过）**

- [ ] 未编译、未部署；当前 RUN 目录仍是 Q2 版 DLL `ecbccada…`。此改动为源码态，需下次统一构建后生效。
- 风险提示：Q2 版与 Q3 源码态二进制不一致，若此时进游戏实测，`[HangarMgr] ATC tokens` 日志仍是 Q2 行为，不能用于验收 Q3。

**进游戏实测（待构建部署后）**

- 大 pad（capacity 4/5/6）上 cap 读到 0 时不再错误回落到 dock 的 2，避免出现"大船占小 pad"的误判。
- 容量确实为 0 的未初始化 pad 被计入 unclassified，走 Q4 的"放行/重试"路径（Q4 将区分"实体库未就绪"与"确认无匹配 pad"）。

## 5. 未闭环 / 移交

- Q3 只处理 `PadCapacityOf` 的 0 值语义与兜底隔离；**未改** `ChoosePad` 里 `if (!cap) { ++unclassified; continue; }` 的处理 —— 这是 Q4"容量全不可读时误拒"的范围。
- 若实测中 dock class override 字段（params+0x68）出现 1 或 >6 的非刻度值，本实现会把 1 归一为 0（合法空路径）但保留 2..6；与引擎 `>= 0` 全盘采纳略有差异，是为防止越界容量污染池的保守选择。
- 地基 Q1/Q2/Q3 静态链已闭合；Q4 仍待处理，按纪律 Q4+ 可继续。
