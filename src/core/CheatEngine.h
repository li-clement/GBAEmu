#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace Core {

class Bus;

// 金手指代码格式分类
enum class CheatFormat : uint8_t {
  Auto = 0,
  CodeBreaker = 1,
  ActionReplayV3 = 2,
  GameSharkV1 = 3,
  Raw = 4,
};

// 单条金手指配置条目
struct CheatEntry {
  std::string name;
  std::string code;
  CheatFormat format = CheatFormat::Auto;
  bool enabled = false;
};

// 单条金手指语法分析与格式识别结果
struct CheatParseResult {
  bool ok = false;
  CheatFormat detectedFormat = CheatFormat::Auto;
  size_t opCount = 0;
  std::string errorMessage;
};

// GBA 金手指核心解析、解密、帧同步与可逆 ROM Patch 管理引擎
class CheatEngine {
public:
  CheatEngine() = default;
  ~CheatEngine() = default;

  // 启用开关与条目更新
  void setEnabled(bool enabled);
  bool isEnabled() const { return enabled_; }

  void setEntries(const std::vector<CheatEntry> &entries);
  const std::vector<CheatEntry> &entries() const { return entries_; }

  size_t enabledCount() const;
  bool hasActiveRamCheats() const { return activeRamCheats_; }
  bool hasActiveRomPatches() const { return !desiredRomPatches_.empty(); }

  // 在 VBlank 帧末执行所有已激活的 RAM 写入与条件金手指
  void applyFrame(Bus &bus);

  // 将当前激活的 ROM Patch 差量同步至 Bus ROM，并精准还原已禁用的补丁
  void syncRomPatches(Bus &bus);

  // 清除并还原当前全部 ROM Patch（不改变外部 entries_ 列表）
  void clearRomPatches(Bus &bus);

  // 卸载/切换 ROM 时丢弃旧 ROM 补丁原值记录（无需回写旧 ROM）
  void onRomUnloaded();

  // 静态语法校验与格式推断工具
  static CheatParseResult validateAndAnalyze(
      const std::string &code, CheatFormat hint = CheatFormat::Auto);
  static std::string formatDisplayName(CheatFormat fmt);

  // libretro .cht 双向解析与序列化工具
  static std::vector<CheatEntry> parseChtText(const std::string &text);
  static std::string serializeChtText(const std::vector<CheatEntry> &entries);

  // 游戏名归一化与匹配打分工具（供内置金手指库自动匹配使用）
  static std::string normalizeGameName(const std::string &name);
  static int scoreGameMatch(const std::string &romFileName,
                            const std::string &romHeaderTitle,
                            const std::string &chtFileName);

  // 编译后的单条内存微指令与 ROM Patch（供内部编译及执行管线使用）
  struct CompiledOp {
    enum class Kind : uint8_t {
      Write8,
      Write16,
      Write32,
      Or16,
      And16,
      Add8,
      Add16,
      Add32,
      RangeWrite8,
      RangeWrite16,
      IndirectWrite8,
      IndirectWrite16,
      IndirectWrite32,
      Slide16,     // CodeBreaker Type 4 步进填充
      SuperWrite16,// CodeBreaker Type 5 批量字节写入
      ArSlide,     // ARv3 80/82/84 增量重复写
      IoWrite16,
      IoWrite32,
      CondIf,      // 条件跳转：条件不成立时跳过 skipOps 条微指令
      Jump,        // 无条件跳过 skipOps 条微指令（用于 IF...ELSE...ENDIF）
      HaltRest,    // PARv3 停止后续本条目执行
    };

    enum class CondOp : uint8_t {
      Eq,
      Ne,
      SignedLt,
      SignedGt,
      UnsignedLt,
      UnsignedGt,
      BitAnd,
      KeyMask,     // CodeBreaker D0000020：低有效按键掩码匹配
      ArButton,    // ARv3 按键条件（L+R 组合）
      AlwaysFalse,
    };

    Kind kind = Kind::Write16;
    CondOp cond = CondOp::Eq;
    uint32_t addr = 0;
    uint32_t value = 0;
    uint32_t step = 0;      // 地址步长（字节）
    uint32_t repeat = 1;    // 重复次数
    int32_t valInc = 0;     // 数值增量或间接寻址偏移
    uint8_t width = 2;      // 1 / 2 / 4 字节
    uint32_t skipOps = 0;   // 条件为假或 Jump 时向前跳过的微指令数
    std::vector<uint8_t> blockBytes; // Type 5 SuperWrite 字节流
  };

  struct RomPatch {
    uint32_t addr = 0;
    uint16_t value = 0;
  };

private:
  struct CompiledCheat {
    std::vector<CompiledOp> ops;
    std::vector<RomPatch> romPatches;
    CheatFormat detectedFormat = CheatFormat::Auto;
  };

  static bool compileCheatInternal(const std::string &code, CheatFormat hint,
                                   CompiledCheat &out, CheatParseResult &info);
  void rebuildActiveCache();

  bool enabled_ = true;
  std::vector<CheatEntry> entries_;
  std::vector<CompiledCheat> compiledEntries_;
  std::vector<size_t> activeRamIndices_;
  std::vector<RomPatch> desiredRomPatches_;
  std::unordered_map<uint32_t, uint16_t> activeRomOriginals_;
  bool activeRamCheats_ = false;
};

} // namespace Core
