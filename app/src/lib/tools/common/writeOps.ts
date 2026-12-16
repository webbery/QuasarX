/**
 * 写操作（副作用操作）的共用文案与工具
 *
 * 工具层遇到写操作时不执行副作用，只返回一句提示；
 * 副作用在各工具文件的 `executeXxx` 里，用户确认后由门禁调用。
 */

/** 写操作统一提示文案 */
export function writeOpNotice(action: string): string {
  return (
    `「${action}」是写操作（会修改本地数据），不能直接执行。` +
    `已由门禁接管：执行前会生成待确认动作卡，用户点击确认后才会真正执行。`
  )
}

/**
 * 把校验错误文案转成 Error
 *
 * 校验函数的错误文案是给模型看的，带「错误：」前缀；
 * execute 是用户点击后调用的，错误要能直接显示出来，去掉前缀更干净。
 */
export function execError(message: string): Error {
  return new Error(String(message ?? "").replace(/^错误：/, ""))
}
