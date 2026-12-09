#pragma once
#include "std_header.h"
#include "peglib.h"
#include "Util/system.h"
#include "DataContext.h"
#include "StrategyNode.h"  // 新增：用于 ArgType

class Server;
class FormulaParser;

namespace statement {
    extern String grammar;

    Map<String, std::function<bool (const context_t& , const context_t& )>>& comparationMap();
    Map<char, std::function<context_t(const context_t& , const context_t&)>>& arithmeticMap();

    bool check_bool(const context_t& feature);

}
// 语句执行结果
struct StatementResult {
    context_t _value;
    bool _has_return;

    StatementResult() : _has_return(false) {}
    StatementResult(const context_t& f) : _value(f), _has_return(true) {}
};

namespace peg{
    class parser;
}

// 截面函数类型
enum class CrossSectionFuncType {
    TOPK,           // topk(expr, k) - 选前 k 名
    BOTTOMK,        // bottomk(expr, k) - 选后 k 名
    RANK,           // rank(expr) - 返回排名 (0~1，最高 1.0)
    ZSCORE,         // zscore(expr) - 标准化
    PERCENTILE,     // pct(expr) - 截面百分位排名 (0~1，最高 1.0)
                    // pct(expr, p) - 截面 p 分位数 (p∈[0,1]，线性插值)
    CS_COUNT,       // cs_count(expr, sign) - 跨标的计数 (>0/<0/==0 的标的数)
    CS_SIZE,        // cs_size() - 返回标的总数
    CS_MEDIAN_FILL, // cs_median_fill(expr) - 截面中位数填补：NaN → 当日截面中位数
    RAW             // 原始分数透传
};

// 截面函数节点（DAG 中的节点）
struct CrossSectionNode {
    String id;                        // 唯一标识，如 "__cs_0__"
    String name;                      // 函数名，如 "topk"
    CrossSectionFuncType type;        // 函数类型
    std::shared_ptr<peg::Ast> exprAst; // 内部表达式 AST
    Vector<String> dependencies;      // 依赖的节点 ID（用于嵌套）
    context_t param;                  // 额外参数（如 topk 的 k 值）

    // 计算结果：key 是 symbol，value 是计算结果（double 或 bool）
    Map<symbol_t, context_t> outputs;

    // 状态标记
    bool computed = false;
    int inDegree = 0;  // 入度，用于拓扑排序

    CrossSectionNode() : type(CrossSectionFuncType::RAW) {}
};

// 截面函数图（管理所有节点和依赖关系）
struct CrossSectionGraph {
    Map<String, CrossSectionNode> nodes;  // 所有节点
    Vector<String> evalOrder;             // 拓扑排序后的求值顺序

    // 添加节点
    CrossSectionNode& addNode(const String& id);

    // 添加依赖：from 依赖 to
    void addEdge(const String& from, const String& to);

    // 拓扑排序，返回是否成功（无环）
    bool topologicalSort();

    // 清空图
    void clear();

    // 判断是否为空
    bool empty() const { return nodes.empty(); }
};

struct symbol_t;

// 解析器定义
class FormulaParser {
    using intrinsic_function = std::function<context_t(const std::vector<context_t>&)>;
public:
    FormulaParser(Server* server);

    bool parse(const String& code);
    bool parse(const String& code, TradeAction action);

    // 持仓提供器：held() 读取当前标的的持仓数量（正=多，负=空）
    using PositionProvider = std::function<int64_t(const symbol_t&)>;
    void setPositionProvider(PositionProvider provider) {
        _positionProvider = std::move(provider);
    }

    // 新增：静态类型验证（在 parse 后调用）
    // availableVars: 可用变量集合，格式为 "symbol.varname" -> ArgType
    bool validate(const Map<String, ArgType>& availableVars);

    // 带 symbol 上下文的版本:
    //   会基于 symbols 展开出 short-name 别名,例如:
    //     full key "sz.900007.close" + symbol sz.900007 → short key "close"
    //   让 identifier "close" 在 validateIdentifier 中能命中表项。
    //   当 symbols 为空时,与单参数版本行为完全一致(向后兼容)。
    bool validate(const Map<String, ArgType>& availableVars,
                  const Vector<symbol_t>& symbols);

    // 获取验证错误信息
    const String& getValidationError() const { return _validationError; }

    List<Pair<symbol_t, TradeAction>> envoke(const Vector<symbol_t>& symbols, const Set<String>& variantNames, DataContext& context);

    /**
     * @brief 数值模式：计算表达式的数值结果（不转为 TradeAction）
     * @param symbols 所有标的
     * @param variantNames 变量名集合
     * @param context 数据上下文
     * @return Map<symbol_t, double> 每个标的的计算结果
     */
    Map<symbol_t, double> computeNumeric(const Vector<symbol_t>& symbols, const Set<String>& variantNames, DataContext& context);

    /**
     * @brief 获取表达式中使用的所有变量名（Identifier）
     * 用于上游数据源节点（如 FundamentalNode）动态推断需要加载的数据
     */
    Set<String> getIdentifiers();

public:
    context_t evalNumber(const symbol_t& symbol, const peg::Ast& ast, DataContext& context);
    context_t evalBoolLiteral(const symbol_t& symbol, const peg::Ast& ast, DataContext& context);
    context_t evalIdentifier(const symbol_t& symbol, const peg::Ast& ast, DataContext& context);
    context_t evalComparison(const symbol_t& symbol, const peg::Ast& ast, DataContext& context);
    context_t evalFunctionCall(const symbol_t& symbol, const peg::Ast& ast, DataContext& context);
    context_t evalTerm(const symbol_t& symbol, const peg::Ast& ast, DataContext& context);
    context_t evalUnary(const symbol_t& symbol, const peg::Ast& ast, DataContext& context);
    context_t evalProgram(const symbol_t& symbol, const peg::Ast& ast, DataContext& context);
    context_t evalOrExpr(const symbol_t& symbol, const peg::Ast& ast, DataContext& context);
    context_t evalAndExpr(const symbol_t& symbol, const peg::Ast& ast, DataContext& context);
    context_t evalNotExpr(const symbol_t& symbol, const peg::Ast& ast, DataContext& context);
    context_t evalNotPrefix(const symbol_t& symbol, const peg::Ast& ast, DataContext& context);
    context_t evalExpression(const symbol_t& symbol, const peg::Ast& ast, DataContext& context);
    context_t evalStatement(const symbol_t& symbol, const peg::Ast& ast, DataContext& context);
    context_t evalPrimary(const symbol_t& symbol, const peg::Ast& ast, DataContext& context);
    context_t evalArithmetic(const symbol_t& symbol, const peg::Ast& ast, DataContext& context);
    context_t evalNode(const symbol_t& symbol, const peg::Ast&, DataContext& context);

private:
    String cleanInputString(const String& input);

    void registerFunction(const std::string& name, intrinsic_function func) {
        _functions[name] = func;
    }

    context_t eval(const symbol_t& symbol, const peg::Ast& ast, DataContext& context);

    context_t evalTrailer(const symbol_t& symbol, const context_t& base, const peg::Ast& ast, DataContext& context);

    context_t evalTimeIndex(const symbol_t& symbol, const context_t& base, const peg::Ast& ast, DataContext& context);

    // 列索引 xgb_probs[0]：读 {symbol}.xgb_probs_0 的最新值，
    // 与 [t] 的时间偏移是两种语法、两种语义
    context_t evalColumnIndex(const symbol_t& symbol, const context_t& base, const peg::Ast& ast, DataContext& context);

    double getHistoricalValue(const symbol_t& symbol, const context_t& base, int time_offset, DataContext& context);

    context_t getVariableValue(const symbol_t& symbol, const String& varName, DataContext* context);

    void printAST(std::shared_ptr<peg::Ast> ast, int lvl = 0);

    bool hasCrossSectionFunctions(const peg::Ast& ast);

    bool isCrossSectionFunction(const String& funName);

    CrossSectionFuncType getFuncType(const String& name);

    // 处理截面函数混合的情况
    List<Pair<symbol_t, TradeAction>> envokeMixedCase(const Vector<symbol_t>& symbols, const Set<String>& variantNames, DataContext& context);

private:

    // ========== 新增：静态类型检查 ==========

    // 表达式类型
    enum class ExprType {
        DOUBLE_SCALAR,
        DOUBLE_TIMESERIES,
        INTEGER_SCALAR,
        INTEGER_TIMESERIES,
        BOOL,
        UNKNOWN
    };

    // 类型推断
    ExprType inferExpressionType(const peg::Ast& ast, const Map<String, ArgType>& availableVars);

    // 验证方法
    bool validateComparison(const peg::Ast& ast, const Map<String, ArgType>& availableVars);
    bool validateArithmetic(const peg::Ast& ast, const Map<String, ArgType>& availableVars);
    bool validateIdentifier(const peg::Ast& ast, const Map<String, ArgType>& availableVars, ExprType& outType);
    bool validateIdentifierName(const String& varName, const Map<String, ArgType>& availableVars, ExprType& outType);
    bool validateTimeOffset(const peg::Ast& ast, ExprType baseType);

    // ColumnIndex 子节点的 Primary（xgb_probs[0]）解析出真实 key：xgb_probs_0。
    // 是 ColumnIndex 就返回 true 并填 outColumnName，否则返回 false。
    bool resolveColumnName(const peg::Ast& primary, String& outColumnName) const;

    String _validationError;  // 存储验证错误信息

private:
    // ========== 新增：基于图的截面函数处理 ==========

    // 从 AST 构建图
    void buildCrossSectionGraph(const peg::Ast& ast);

    // 执行图计算
    void computeCrossSectionGraph(const Vector<symbol_t>& symbols, DataContext& context);

    // 计算单个节点
    void computeNode(CrossSectionNode& node, const Vector<symbol_t>& symbols, DataContext& context);

    // 从表达式提取截面函数并建图（递归）
    std::string extractAndBuildGraph(const peg::Ast& node, int& counter);

    // 递归遍历 AST，提取所有 Identifier 名称
    void extractIdentifiers(const peg::Ast& ast, Set<String>& out);

private:
    peg::parser _parser;
    String _codes;
    std::shared_ptr<peg::Ast> _ast;
    Server* _server;
    TradeAction _default;

    // AST FunctionCall 节点地址 → 截面节点 ID 映射
    // 每个 FunctionCall AST 节点地址唯一，天然区分同名函数的不同调用
    std::map<const void*, String> _csAstNodeToId;

    // 截面函数图
    CrossSectionGraph _csGraph;

    bool _init: 1 = false; // 是否已经初始化parser
    bool _hasCross: 1 = false; // 是否有截面函数

    std::unordered_map<String, intrinsic_function> _functions;

    // held() 的持仓来源，未设置时 held() 返回 0
    PositionProvider _positionProvider;
};
