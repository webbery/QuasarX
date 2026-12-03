/**
 * 会话生命周期：退出程序时清掉本地 token。
 *
 * 协议：主进程 → 渲染进程 'app-before-close'，渲染进程清完 → 主进程 'app-close-ack'。
 */
import { ipcRenderer } from 'electron'

/** 主进程 → 渲染进程：准备退出，请清 token */
const REQ_CHANNEL = 'app-before-close'
/** 渲染进程 → 主进程：token 已清 */
const ACK_CHANNEL = 'app-close-ack'

/** 清掉本地 token */
export function clearLocalToken(): void {
  try {
    localStorage.removeItem('token')
  } catch (err) {
    console.error('[session] 清 token 失败:', err)
  }
}

/** 注册「退出前清 token」的监听，应用启动时调用一次即可 */
export function installExitTokenCleanup(): void {
  if (!ipcRenderer?.on) return

  ipcRenderer.on(REQ_CHANNEL, () => {
    clearLocalToken()
    ipcRenderer.send(ACK_CHANNEL)
  })
}
