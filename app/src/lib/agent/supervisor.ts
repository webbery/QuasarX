/**
 * Supervisor StateGraph
 *
 * 核心架构：
 * 1. Supervisor Node（LLM 路由决策）
 * 2. Chat / Strategy / Risk / Portfolio Agent Nodes
 * 3. 条件边（Conditional Edges）：根据 Supervisor 决策路由到对应 Agent
 * 4. Agent 完成后返回 Supervisor，形成循环
 * 5. Supervisor 决定 respond 时结束
 *
 * max_iterations: 200 / recursion_limit: 450
 */

import { StateGraph, type BaseCheckpointSaver } from "@langchain/langgraph";
import { AIMessage, HumanMessage, SystemMessage, ToolMessage } from "@langchain/core/messages";
import { createLLM, getAgentConfig, type AgentConfig } from ".";

import { GraphState, GraphStateType, AgentType, RouterDecision, AGENT_SYSTEM_PROMPTS, UsageReporter, MemoryRuntime } from "./types";
import { createAgentNode, stripToolCalls } from "./agents";
import { internalTools, INTERNAL_TOOL_AGENT_MAP } from "./internalTools";
import { AgentEvent } from "./types";

/** Supervisor ↔ Agent 往返的最大轮数 */
export const MAX_ITERATIONS = 200;

/**
 * LangGraph 的 recursionLimit 数的是「节点执行步数」，不是迭代轮数。
 * 每轮迭代 = supervisor 节点 + agent 节点 = 2 步，
 * 留 25% 余量，避免 recursionLimit 比 MAX_ITERATIONS 先触顶。
 */
export const RECURSION_LIMIT = MAX_ITERATIONS * 2 + 50;

/** Supervisor LLM（仅用于路由决策，不绑定 Tool） */
function createSupervisorLLM(config?: AgentConfig) {
  const resolved = config ?? getAgentConfig();
  if (!resolved) {
    throw new Error("LLM 配置未设置");
  }
  // Supervisor 需要较强的推理能力，使用稍低的 temperature
  const llm = createLLM({ ...resolved });
  // @ts-ignore - temperature 在创建后可修改
  llm.temperature = 0.2;
  return llm;
}

/**
 * Supervisor 路由决策 Node
 * 分析当前状态，决定下一步交给哪个 Agent，或直接回复
 */
async function supervisorNode(
  state: GraphStateType,
  emitEvent?: (event: AgentEvent) => void,
  onUsage?: UsageReporter,
  signal?: AbortSignal,
  config?: AgentConfig,
): Promise<Partial<GraphStateType>> {
  const { messages, userInput, iterationCount, maxIterations, shouldEnd } = state;

  // ★ 调试日志：打印收到的 state
  console.log('=== [Supervisor Node] 开始执行 ===');
  console.log('[Supervisor] 输入状态:', {
    messagesLength: messages.length,
    userInput: userInput?.substring(0, 100),
    iterationCount,
    maxIterations,
    shouldEnd,
    sessionId: state.sessionId,
    activeAgent: state.activeAgent,
    routerDecision: state.routerDecision,
  });

  // 详细打印 messages 内容
  if (messages.length > 0) {
    console.log('[Supervisor] 历史消息详情:');
    messages.forEach((m, idx) => {
      const content = typeof m.content === 'string' ? m.content.substring(0, 120) : '[complex]';
      console.log(`  [${idx}] ${m.constructor.name} (role: ${m._getType?.() || 'unknown'}): ${content}`);
    });
  } else {
    console.log('[Supervisor] ⚠️ 历史消息为空，本次仅依赖当前 userInput');
  }

  // 如果 Agent 已经产生回复，直接结束图循环
  if (shouldEnd) {
    emitEvent?.({
      agent: "supervisor",
      content: "检测到 Agent 已产生回复，提前结束图循环",
      eventType: "thought",
      timestamp: Date.now(),
    });

    // ★ 从 messages 中提取最后一条 AIMessage 作为最终回复
    let extractedResponse = "";
    for (let i = messages.length - 1; i >= 0; i--) {
      const msg = messages[i];
      if (msg instanceof AIMessage) {
        const content = typeof msg.content === 'string' ? msg.content : '';
        if (content) {
          extractedResponse = content;
          break;
        }
      }
    }

    return {
      routerDecision: "respond",
      activeAgent: null,
      finalResponse: extractedResponse,
    };
  }

  // 构建 Supervisor 消息
  const systemPrompt = AGENT_SYSTEM_PROMPTS.supervisor;

  // 如果这是第一轮对话，添加用户输入
  // 转交消息带 tool_calls，拼历史前剥掉
  const historyMessages = messages
    .filter(
      (m): m is HumanMessage | AIMessage =>
        m instanceof HumanMessage || m instanceof AIMessage,
    )
    .map((m) => stripToolCalls(m, "[转交]"));

  // 记忆上下文：由渲染进程注入，null 或空白表示本轮不注入
  const memoryContext = state.memoryContext;
  const memoryEnabled = !!memoryContext && !!memoryContext.trim();
  console.log('[Supervisor] 记忆上下文:', {
    enabled: memoryEnabled,
    length: memoryContext?.length ?? 0,
    preview: memoryContext ? memoryContext.substring(0, 300) : null,
  });

  const supervisorMessages: Array<SystemMessage | HumanMessage | AIMessage> = [
    new SystemMessage(systemPrompt),
    // 记忆上下文紧跟 system prompt，排在历史之前 —— 不会被历史截断吃掉
    ...(memoryContext && memoryContext.trim() ? [new SystemMessage(memoryContext)] : []),
    ...historyMessages.slice(-20), // 只保留最近 20 条历史
  ];
  console.log('[Supervisor] 本次请求消息构成:', {
    total: supervisorMessages.length,
    hasMemory: memoryEnabled,
    historyCount: historyMessages.slice(-20).length,
  });

  // 如果有新的用户输入
  if (userInput && iterationCount === 0) {
    supervisorMessages.push(new HumanMessage(userInput));
  }

  let llm: any;
  try {
    llm = createSupervisorLLM(config);
  } catch (err) {
    console.error('[LangGraph] Supervisor 创建 LLM 失败:', err);
    emitEvent?.({
      agent: "supervisor",
      content: `LLM 初始化失败: ${err instanceof Error ? err.message : String(err)}`,
      eventType: "error",
      timestamp: Date.now(),
    });
    return {
      routerDecision: "respond",
      activeAgent: null,
      finalResponse: "",
    };
  }

  let response: any;
  try {
    response = await llm.invoke(supervisorMessages, { signal });
  } catch (err) {
    console.error('[LangGraph] Supervisor LLM 调用失败:', err);
    emitEvent?.({
      agent: "supervisor",
      content: `LLM 调用失败: ${err instanceof Error ? err.message : String(err)}`,
      eventType: "error",
      timestamp: Date.now(),
    });
    // 向上抛出，由会话层展示错误并提供重试入口；吞掉会让 UI 只显示「未返回回复」
    throw err;
  }

  // 上报 Supervisor 本次 LLM 调用的 token 用量
  const supervisorUsage = (response as any)?.usage_metadata;
  if (supervisorUsage) {
    const promptTokens = supervisorUsage.input_tokens ?? 0;
    const completionTokens = supervisorUsage.output_tokens ?? 0;
    const totalTokens = supervisorUsage.total_tokens ?? promptTokens + completionTokens;
    if (totalTokens) onUsage?.({ promptTokens, completionTokens, totalTokens });
  }

  // 解析路由决策
  // 提取 LLM 的实际文本输出
  // Anthropic 格式: [{ type: 'thinking', ... }, { type: 'text', text: '{"next": "chat"}' }]
  // OpenAI 格式: 直接是字符串
  let content = "";
  if (typeof response.content === "string") {
    content = response.content;
  } else if (Array.isArray(response.content)) {
    // 从 Anthropic 格式中提取 text 块（跳过 thinking 块）
    for (const block of response.content) {
      if (block.type === 'text' && block.text) {
        content = block.text;
        break;
      }
    }
  }

  console.log('[Supervisor] LLM 原始输出:', content.substring(0, 200))

  let decision: RouterDecision = "respond";
  let finalResponse = "";

  // 尝试解析 JSON 决策
  const jsonMatch = content.match(/\{[\s\S]*"next"\s*:\s*"([^"]+)"[\s\S]*\}/);
  if (jsonMatch) {
    try {
      const jsonStr = jsonMatch[0];
      const parsed = JSON.parse(jsonStr.replace(/```json\s*|\s*```/g, ""));
      decision = parsed.next as RouterDecision;
      if (decision === "respond" && parsed.response) {
        finalResponse = parsed.response;
      }
    } catch {
      // JSON 解析失败，默认 respond
      decision = "respond";
    }
  } else if (content.includes('"respond"') || content.includes('"next": "respond"')) {
    decision = "respond";
  } else if (content.includes('"chat"')) {
    decision = "chat";
  } else if (content.includes('"strategy"')) {
    decision = "strategy";
  } else if (content.includes('"risk"')) {
    decision = "risk";
  } else if (content.includes('"portfolio"')) {
    decision = "portfolio";
  } else if (content.includes('"analysis"')) {
    decision = "analysis";
  }

  // 检查是否超过最大迭代次数
  if (iterationCount >= maxIterations) {
    decision = "respond";
    finalResponse = "已达到最大迭代次数限制。";
  }

  emitEvent?.({
    agent: "supervisor",
    content: `路由决策: ${decision}${iterationCount > 0 ? ` (第${iterationCount}轮)` : ''}`,
    eventType: "thought",
    timestamp: Date.now(),
  });

  console.log('[Supervisor] 路由决策输出:', {
    decision,
    finalResponse: finalResponse?.substring(0, 80),
    willEnd: decision === 'respond',
  });
  console.log('=== [Supervisor Node] 执行结束 ===\n');

  return {
    routerDecision: decision,
    activeAgent: decision === "respond" ? null : (decision as AgentType),
    finalResponse,
  };
}

/**
 * 路由函数：根据 Supervisor 决策路由到对应 Agent
 */
function routeToAgent(state: GraphStateType): string {
  const { routerDecision } = state;

  switch (routerDecision) {
    case "chat":
      return "chatAgent";
    case "strategy":
      return "strategyAgent";
    case "risk":
      return "riskAgent";
    case "portfolio":
      return "portfolioAgent";
    case "analysis":
      return "analysisAgent";
    case "respond":
    default:
      return "__end__";
  }
}

/**
 * 检查是否需要路由到内部 Tool 对应的 Agent
 * 当 Agent 调用了 ask_xxx Tool 时，Supervisor 自动路由到对应 Agent
 */
function checkInternalToolRouting(state: GraphStateType): string {
  const { messages, iterationCount, maxIterations } = state;

  // 检查超过最大迭代
  if (iterationCount >= maxIterations) {
    return "supervisor"; // 返回 Supervisor 强制结束
  }

  // 检查最后一条 AI 消息是否有 ask_xxx Tool 调用
  const lastMessage = messages[messages.length - 1];
  if (lastMessage instanceof AIMessage && lastMessage.tool_calls) {
    for (const tc of lastMessage.tool_calls) {
      const targetAgent = INTERNAL_TOOL_AGENT_MAP[tc.name];
      if (targetAgent) {
        return `${targetAgent}Agent`;
      }
    }
  }

  // 没有内部 Tool 调用，返回 Supervisor 重新路由
  return "supervisor";
}

/**
 * 构建并编译 Supervisor StateGraph
 *
 * @param emitEvent 事件回调，用于向 UI 推送 Agent 工作流事件
 * @param checkpointer Checkpoint 持久化器（用于多轮对话上下文恢复）
 * @param signal AbortSignal，透传给各节点的 LLM 调用以便中止
 * @param memory 记忆运行时：提供记忆上下文与记忆工具，缺省时各节点不注入记忆
 * @returns 编译后的图
 */
export function buildSupervisorGraph(
  emitEvent?: (event: AgentEvent) => void,
  checkpointer?: BaseCheckpointSaver,
  onUsage?: UsageReporter,
  signal?: AbortSignal,
  config?: AgentConfig,
  memory?: MemoryRuntime,
) {
  const workflow = new StateGraph(GraphState);

  // === 添加节点 ===

  // Supervisor Node
  workflow.addNode("supervisor", async (state: GraphStateType) => {
    return supervisorNode(state, emitEvent, onUsage, signal, config);
  });

  // Chat Agent Node
  workflow.addNode("chatAgent", async (state: GraphStateType) => {
    const node = createAgentNode("chat", emitEvent, internalTools, onUsage, signal, config, undefined, memory);
    return node(state);
  });

  // Strategy Agent Node
  workflow.addNode("strategyAgent", async (state: GraphStateType) => {
    const node = createAgentNode("strategy", emitEvent, internalTools, onUsage, signal, config, undefined, memory);
    return node(state);
  });

  // Risk Agent Node
  workflow.addNode("riskAgent", async (state: GraphStateType) => {
    const node = createAgentNode("risk", emitEvent, internalTools, onUsage, signal, config, undefined, memory);
    return node(state);
  });

  // Portfolio Agent Node
  workflow.addNode("portfolioAgent", async (state: GraphStateType) => {
    const node = createAgentNode("portfolio", emitEvent, internalTools, onUsage, signal, config, undefined, memory);
    return node(state);
  });

  // Analysis Agent Node
  workflow.addNode("analysisAgent", async (state: GraphStateType) => {
    const node = createAgentNode("analysis", emitEvent, internalTools, onUsage, signal, config, undefined, memory);
    return node(state);
  });

  // === 添加边 ===

  // 入口 → Supervisor
  // @ts-ignore - LangGraph 类型推断需要，但节点名称是有效的
  workflow.addEdge("__start__", "supervisor");

  // Supervisor → 条件路由
  // @ts-ignore - LangGraph 类型推断需要，但节点名称是有效的
  workflow.addConditionalEdges("supervisor", routeToAgent, {
    chatAgent: "chatAgent",
    strategyAgent: "strategyAgent",
    riskAgent: "riskAgent",
    portfolioAgent: "portfolioAgent",
    analysisAgent: "analysisAgent",
    __end__: "__end__",
  });

  // 各 Agent 完成后 → 检查内部 Tool 调用或返回 Supervisor
  // @ts-ignore - LangGraph 类型推断需要
  workflow.addConditionalEdges("chatAgent", checkInternalToolRouting, {
    supervisor: "supervisor",
    chatAgent: "chatAgent",
    strategyAgent: "strategyAgent",
    riskAgent: "riskAgent",
    portfolioAgent: "portfolioAgent",
    analysisAgent: "analysisAgent",
  });

  // @ts-ignore - LangGraph 类型推断需要
  workflow.addConditionalEdges("strategyAgent", checkInternalToolRouting, {
    supervisor: "supervisor",
    chatAgent: "chatAgent",
    strategyAgent: "strategyAgent",
    riskAgent: "riskAgent",
    portfolioAgent: "portfolioAgent",
    analysisAgent: "analysisAgent",
  });

  // @ts-ignore - LangGraph 类型推断需要
  workflow.addConditionalEdges("riskAgent", checkInternalToolRouting, {
    supervisor: "supervisor",
    chatAgent: "chatAgent",
    strategyAgent: "strategyAgent",
    riskAgent: "riskAgent",
    portfolioAgent: "portfolioAgent",
    analysisAgent: "analysisAgent",
  });

  // @ts-ignore - LangGraph 类型推断需要
  workflow.addConditionalEdges("portfolioAgent", checkInternalToolRouting, {
    supervisor: "supervisor",
    chatAgent: "chatAgent",
    strategyAgent: "strategyAgent",
    riskAgent: "riskAgent",
    portfolioAgent: "portfolioAgent",
    analysisAgent: "analysisAgent",
  });

  // @ts-ignore - LangGraph 类型推断需要
  workflow.addConditionalEdges("analysisAgent", checkInternalToolRouting, {
    supervisor: "supervisor",
    chatAgent: "chatAgent",
    strategyAgent: "strategyAgent",
    riskAgent: "riskAgent",
    portfolioAgent: "portfolioAgent",
    analysisAgent: "analysisAgent",
  });

  // 编译图
  return workflow.compile({
    checkpointer,
  });
}

/**
 * 运行 Supervisor 图
 *
 * @param userInput 用户输入
 * @param sessionId 会话 ID（同时作为 LangGraph thread_id）
 * @param checkpointer Checkpoint 持久化器（可选）
 *   注意：历史由 historyMessages 手动注入，是唯一事实来源。
 *   传入 checkpointer 时 LangGraph 会把已存 checkpoint 与注入历史 concat，
 *   跨轮次会造成历史重复 —— 所以分支模式下不传，checkpoint 仅作可选审计轨迹。
 * @param emitEvent 事件回调
 * @param historyMessages 手动注入的历史消息历史（优先级高于 checkpoint 恢复）
 * @param signal AbortSignal 用于中止请求
 * @param memory 记忆运行时：记忆上下文写入图状态，各节点据此注入；缺省时不注入
 * @returns 最终状态
 */
export async function runSupervisorGraph(
  userInput: string,
  sessionId: string,
  checkpointer?: BaseCheckpointSaver,
  emitEvent?: (event: AgentEvent) => void,
  historyMessages?: Array<HumanMessage | AIMessage>,
  onUsage?: UsageReporter,
  signal?: AbortSignal,
  config?: AgentConfig,
  memory?: MemoryRuntime,
) {
  const graph = buildSupervisorGraph(emitEvent, checkpointer, onUsage, signal, config, memory);

  // 调试：尝试从 checkpoint 恢复历史
  if (checkpointer) {
    const debugConfig = { configurable: { thread_id: sessionId } };
    const savedTuple = await checkpointer.getTuple(debugConfig);
    if (savedTuple) {
      const channelValues = savedTuple.checkpoint.channel_values as Record<string, any> | undefined;
      const checkpointMessages: any[] = Array.isArray(channelValues?.messages) ? channelValues.messages : [];
      console.log('[LangGraph Checkpoint] 找到历史 checkpoint:', {
        checkpointId: savedTuple.config.configurable?.checkpoint_id,
        messagesCount: checkpointMessages.length,
        messagesPreview: checkpointMessages.map((m: any) => ({
          type: m.lc?.id?.[m.lc.id.length - 1] || m.constructor?.name || 'unknown',
          role: m._getType?.(),
          contentPreview: typeof m.content === 'string' ? m.content.substring(0, 80) : '[complex]',
        })),
      });
    } else {
      console.log('[LangGraph Checkpoint] 未找到历史，首次对话');
    }
  }

  // 决定使用哪组历史消息：优先使用手动注入的 historyMessages
  const initialMessages = historyMessages || [];
  console.log('[LangGraph] 初始状态构建:', {
    source: historyMessages ? '手动注入 (chatStore)' : '空数组',
    messagesLength: initialMessages.length,
    userInput: userInput?.substring(0, 50),
    sessionId,
    memoryContextLength: memory?.context?.length ?? 0,
    memoryBankId: memory?.bankId ?? null,
    hasMemoryStore: !!memory?.store,
  });

  const initialState: GraphStateType = {
    messages: initialMessages,
    activeAgent: null,
    routerDecision: null,
    iterationCount: 0,
    maxIterations: MAX_ITERATIONS,
    agentEvents: [],
    shouldEnd: false,
    finalResponse: "",
    sessionId,
    userInput,
    memoryContext: memory?.context ?? null,
  };

  const result = await graph.invoke(initialState, {
    configurable: {
      thread_id: sessionId,
    },
    recursionLimit: RECURSION_LIMIT,
    signal,
  });

  console.log('[LangGraph] 执行完成:', {
    resultMessagesLength: result.messages?.length || 0,
    resultMessagesPreview: result.messages?.slice(-4).map((m: any) => ({
      type: m.constructor?.name || 'unknown',
      role: m._getType?.(),
      contentPreview: typeof m.content === 'string' ? m.content.substring(0, 80) : '[complex]',
    })),
    finalResponse: result.finalResponse?.substring(0, 80),
    shouldEnd: result.shouldEnd,
    iterationCount: result.iterationCount,
  });

  return result;
}
