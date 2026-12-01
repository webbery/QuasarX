/**
 * 浅比较工具
 *
 * 为什么需要它：产物数据会被「写回产物 → 换新的 payload 对象 → 唤醒
 * watch(props.spec) 的组件」这条链传递。如果内容没变也换引用，接收方
 * （比如进度卡的绑定）会被无意义地唤醒，反复重启轮询。
 *
 * 浅比较够用：进度数据、表格数据都是**扁平**的（label / status / step /
 * detail 这类标量字段），不存在需要深比较的嵌套结构。
 */

/**
 * 两个扁平对象是否内容相同。
 *
 * - 键的集合必须一致（多一个少一个都算不同）
 * - 对应键的值用 Object.is 比较（NaN === NaN 视为相同）
 */
export function shallowEqual(
  a: Record<string, unknown> | undefined,
  b: Record<string, unknown> | undefined,
): boolean {
  if (a === b) return true
  if (!a || !b) return false

  const ka = Object.keys(a)
  const kb = Object.keys(b)
  if (ka.length !== kb.length) return false

  for (const k of ka) {
    if (!Object.prototype.hasOwnProperty.call(b, k)) return false
    if (!Object.is(a[k], b[k])) return false
  }
  return true
}
