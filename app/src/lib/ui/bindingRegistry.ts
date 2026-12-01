/**
 * UI 绑定的生命周期登记
 *
 * 产物卡片自己管理绑定，对话终止由会话层统一停掉在跑的绑定。
 */

/** 停止一个绑定的回调 */
type BindingStop = () => void

const stops = new Map<string, BindingStop>()

/**
 * 登记一个绑定句柄，返回注销函数。
 *
 * 同 id 重复登记会先停掉旧的句柄。
 */
export function registerBindingStop(id: string, stop: BindingStop): () => void {
  const prev = stops.get(id)
  if (prev && prev !== stop) prev()
  stops.set(id, stop)
  return () => {
    if (stops.get(id) === stop) stops.delete(id)
  }
}

/** 停掉并注销指定 id 的绑定 */
export function stopBindingById(id: string): void {
  const stop = stops.get(id)
  if (!stop) return
  stops.delete(id)
  stop()
}

/** 停掉全部登记在册的绑定 */
export function stopAllBindings(): void {
  const list = Array.from(stops.values())
  stops.clear()
  for (const stop of list) {
    try {
      stop()
    } catch {
      /* 单个绑定停不掉不影响其它 */
    }
  }
}
