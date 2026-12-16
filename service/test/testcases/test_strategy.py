import requests
import sys
from pathlib import Path
from tool import (
    check_response, BASE_URL, VERIFY_SSL, DEBUG_DIR,
    api_run_strategy, api_stop_strategy, api_cleanup_strategy,
    ensure_script_models,
)
import pytest
import json
import os
import time

@pytest.mark.usefixtures("auth_token")
class TestStrategy:
    STRATEGY_NAME = 'test_ma_strategy'

    def _auth_kwargs(self, auth_token):
        kwargs = {'verify': False}
        if auth_token and len(auth_token) > 10:
            kwargs['headers'] = {'Authorization': auth_token}
        return kwargs

    def load_script(self, script_path):
        with open(script_path, 'r', encoding='utf-8') as file:
            return json.load(file)

    def get_all_strategies(self, auth_token):
        """获取所有策略列表（已解包 response.strategies）

        GET /strategy 返回 wrapper dict {"strategies": [...], "failed": [...]}，
        见 restapi.yaml 的 StrategyListResponse schema。
        本方法返回 strategies 数组，方便 verify_strategy_list_format / find_strategy
        等调用方按 list 处理；如需 failed 信息请直接调 GET /strategy 自行解包。
        """
        kwargs = self._auth_kwargs(auth_token)
        response = requests.get(f"{BASE_URL}/strategy", **kwargs)
        data = check_response(response)
        if isinstance(data, dict) and "strategies" in data:
            return data["strategies"]
        return data

    def find_strategy(self, status_list, name):
        """在状态列表中查找策略"""
        for s in status_list:
            if s.get('name') == name:
                return s
        return None


    def _use_real_symbol(self, script, symbol="sz.000001"):
        """将脚本中 QuoteInputNode 的 code 改为真实标的。

        ma_graph_strategy.json 默认使用合成标的 sz.900005，该标的在 TickFlow 实时行情中
        不存在，导致策略 worker 永远收不到 quote、epochCount 始终为 0。
        在 tickflow 模式的测试中，需要把 code 替换为 pool 中的真实标的。
        """
        for node in script.get('nodes', []):
            if node.get('data', {}).get('nodeType') == 'input':
                node['data']['params']['code'] = {'value': [symbol], 'type': 'text'}
                break

    @pytest.mark.timeout(10)
    def test_upload_model(self, auth_token):
        kwargs = self._auth_kwargs(auth_token)

        model_path = "../models/lstm_model.onnx"
        if not os.path.exists(model_path):
            pytest.skip(f"模型文件不存在: {model_path}")

        with open(model_path, "rb") as f:
            files = {"file": ("lstm_model.onnx", f)}
            response = requests.put(
                f"{BASE_URL}/strategy/node",
                files=files,
                **kwargs
            )
        check_response(response)

    @pytest.mark.timeout(120)
    def test_strategy_lifecycle(self, auth_token, is_backtest):
        """完整生命周期测试：部署 → 停止 → 再运行 → 再停止 → 删除

        每个阶段后调用 GET /strategy 验证列表状态和返回格式。
        每次变更后等待 15s 确保行情数据到达并更新 epochCount。
        """
        if is_backtest:
            pytest.skip("回测模式下不支持策略生命周期操作（stop/run）")

        lifecycle_name = 'test_lifecycle'
        api_cleanup_strategy(auth_token, lifecycle_name)

        script_path = './script/ma_graph_strategy.json'
        script = self.load_script(script_path)
        self._use_real_symbol(script)
        kwargs = self._auth_kwargs(auth_token)

        def verify_strategy_list_format(strategies, expected_running=None, expect_epoch_count_increase=None):
            """验证策略列表格式：每项必须有 name、running、epochCount、lastHeartbeat 字段

            兼容两种输入形态：
            - list[StrategyStatus]：直接断言
            - dict（StrategyListResponse wrapper）：解包 strategies 字段
            """
            if isinstance(strategies, dict) and "strategies" in strategies:
                strategies = strategies["strategies"]
            assert isinstance(strategies, list)
            target = None
            for item in strategies:
                assert 'name' in item, "策略列表项缺少 'name' 字段"
                assert 'running' in item, "策略列表项缺少 'running' 字段"
                assert isinstance(item['running'], bool), "'running' 字段应为布尔值"
                assert 'epochCount' in item, "策略列表项缺少 'epochCount' 字段"
                assert 'lastHeartbeat' in item, "策略列表项缺少 'lastHeartbeat' 字段"
                assert isinstance(item['epochCount'], int), "'epochCount' 字段应为整数"
                assert isinstance(item['lastHeartbeat'], int), "'lastHeartbeat' 字段应为整数"
                if item['name'] == lifecycle_name:
                    target = item

            if expected_running is not None and target is not None:
                assert target['running'] == expected_running, \
                    f"'{lifecycle_name}' 的 running 应为 {expected_running}"

            if expect_epoch_count_increase is not None and target is not None:
                prev_count, prev_ts = expect_epoch_count_increase
                assert target['epochCount'] >= prev_count, \
                    f"'{lifecycle_name}' 的 epochCount({target['epochCount']}) 不应小于之前的值({prev_count})"
                if target['running']:
                    assert target['lastHeartbeat'] >= prev_ts, \
                        f"运行中的 '{lifecycle_name}' lastHeartbeat({target['lastHeartbeat']}) 不应小于之前的值({prev_ts})"

            return target

        # 1. 部署
        kwargs['json'] = {'mode': 0, 'name': lifecycle_name, 'script': script}
        resp = requests.post(f"{BASE_URL}/strategy", **kwargs)
        data = check_response(resp)
        assert data['running'] is True, "部署后策略应处于运行状态"

        # 验证部署后策略列表
        time.sleep(15)  # TickFlow 查询间隔为 10s + 网络延迟 + 数据发布，至少需要 15s 才能收到第一笔行情
        strategies = self.get_all_strategies(auth_token)
        found = verify_strategy_list_format(strategies, expected_running=True)
        assert found is not None, "部署的策略应在策略列表中"
        assert found['epochCount'] > 0, "运行中的策略 epochCount 应大于 0"
        assert found['lastHeartbeat'] > 0, "运行中的策略 lastHeartbeat 应大于 0"
        prev_epoch = found['epochCount']
        prev_heartbeat = found['lastHeartbeat']

        # 2. 停止
        data = api_stop_strategy(auth_token, lifecycle_name)
        assert data['running'] is False, "停止后策略应处于停止状态"

        # 验证停止后策略列表
        time.sleep(15)
        strategies = self.get_all_strategies(auth_token)
        found = verify_strategy_list_format(strategies, expected_running=False,
                                            expect_epoch_count_increase=(prev_epoch, prev_heartbeat))
        assert found is not None, "停止后策略仍应在列表中"
        prev_epoch = found['epochCount']
        prev_heartbeat = found['lastHeartbeat']

        # 3. 再运行
        data = api_run_strategy(auth_token, lifecycle_name)
        assert data['running'] is True, "再运行后策略应处于运行状态"

        # 验证再运行后策略列表
        time.sleep(15)
        strategies = self.get_all_strategies(auth_token)
        found = verify_strategy_list_format(strategies, expected_running=True,
                                            expect_epoch_count_increase=(prev_epoch, prev_heartbeat))
        assert found is not None, "再运行后策略仍应在列表中"
        assert found['epochCount'] >= prev_epoch, "再运行后 epochCount 不应回退"
        prev_epoch = found['epochCount']
        prev_heartbeat = found['lastHeartbeat']

        # 4. 再停止
        data = api_stop_strategy(auth_token, lifecycle_name)
        assert data['running'] is False, "再停止后策略应处于停止状态"

        # 验证再停止后策略列表
        time.sleep(15)
        strategies = self.get_all_strategies(auth_token)
        found = verify_strategy_list_format(strategies, expected_running=False,
                                            expect_epoch_count_increase=(prev_epoch, prev_heartbeat))
        assert found is not None, "再停止后策略仍应在列表中"

        # 5. 删除
        kwargs['json'] = {'name': lifecycle_name}
        resp = requests.delete(f"{BASE_URL}/strategy", **kwargs)
        data = check_response(resp)
        assert data['message'] == 'success', "删除应成功"

        # 验证删除后策略列表
        strategies = self.get_all_strategies(auth_token)
        verify_strategy_list_format(strategies)
        found = self.find_strategy(strategies, lifecycle_name)
        assert found is None, "删除的策略不应在策略列表中"

    @pytest.mark.timeout(30)
    def test_redeploy_overwrite(self, auth_token, is_backtest):
        """重复部署同名策略，应覆盖成功"""
        if is_backtest:
            pytest.skip("回测模式下不支持重复部署操作")

        redeploy_name = 'test_redeploy'
        api_cleanup_strategy(auth_token, redeploy_name)

        script_path = './script/ma_graph_strategy.json'
        script = self.load_script(script_path)
        kwargs = self._auth_kwargs(auth_token)

        # 第一次部署
        kwargs['json'] = {'mode': 0, 'name': redeploy_name, 'script': script}
        resp = requests.post(f"{BASE_URL}/strategy", **kwargs)
        check_response(resp)

        # 第二次部署（覆盖）— 需要 force=true，否则同名运行中策略会被 409 拒绝
        kwargs['json'] = {'mode': 0, 'name': redeploy_name, 'script': script, 'force': True}
        resp = requests.post(f"{BASE_URL}/strategy", **kwargs)
        data = check_response(resp)
        assert data['message'] == 'success', "重复部署应成功"
        assert data['name'] == redeploy_name
        assert data['running'] is True

        # 清理
        api_cleanup_strategy(auth_token, redeploy_name)

    @pytest.mark.timeout(10)
    def test_stop_nonexistent_strategy(self, auth_token, is_backtest):
        """停止不存在的策略，服务不应崩溃"""
        if is_backtest:
            pytest.skip("回测模式下不支持停止操作")

        kwargs = self._auth_kwargs(auth_token)
        kwargs['json'] = {'mode': 2, 'name': 'nonexistent_strategy_12345'}

        try:
            response = requests.post(f"{BASE_URL}/strategy", **kwargs, timeout=5)
            # 服务不崩溃即可，状态码可以是 400/404/500
            assert response.status_code in (200, 400, 404, 500)
        except requests.exceptions.RequestException:
            pytest.fail("停止不存在策略时服务无响应")

    @pytest.mark.timeout(30)
    def test_list_strategies_with_pools(self, auth_token, is_backtest):
        """GET /strategy?include=pools 应在每个策略项返回 symbols 数组

        验证 StrategyHandler::get 的 ?include=pools query 解析逻辑：
        - 默认 GET 不应带 symbols 字段（避免无关请求拖大响应体）
        - include=pools 时每条 strategies[].symbols 是字符串数组
        - 数组内容应包含该策略 QuoteInputNode 配置的 code（来自 ma_graph_strategy.json 的 sz.900005）
        """
        pools_name = 'test_pools_query'
        api_cleanup_strategy(auth_token, pools_name)

        script_path = './script/ma_graph_strategy.json'
        script = self.load_script(script_path)
        kwargs = self._auth_kwargs(auth_token)

        # 1. 部署一个简单策略（ma_graph_strategy.json 内含 code: ["sz.900005"]）
        kwargs['json'] = {'mode': 0, 'name': pools_name, 'script': script}
        resp = requests.post(f"{BASE_URL}/strategy", **kwargs)
        data = check_response(resp)
        assert data['running'] is True, "部署后策略应处于运行状态"

        try:
            # 2. 默认 GET：不应包含 symbols 字段
            resp = requests.get(f"{BASE_URL}/strategy", **kwargs)
            strategies = check_response(resp)
            if isinstance(strategies, dict) and "strategies" in strategies:
                strategies = strategies["strategies"]
            target = self.find_strategy(strategies, pools_name)
            assert target is not None, "部署的策略应出现在列表中"
            assert 'symbols' not in target, \
                "默认 GET /strategy 不应返回 symbols 字段（仅 include=pools 时）"

            # 3. include=pools：每条 strategies[].symbols 应为字符串数组
            resp = requests.get(f"{BASE_URL}/strategy?include=pools", **kwargs)
            strategies = check_response(resp)
            if isinstance(strategies, dict) and "strategies" in strategies:
                strategies = strategies["strategies"]
            target = self.find_strategy(strategies, pools_name)
            assert target is not None, "include=pools 列表应包含部署的策略"
            assert 'symbols' in target, "include=pools 时应附加 symbols 字段"
            assert isinstance(target['symbols'], list), "symbols 应为数组"
            assert all(isinstance(s, str) for s in target['symbols']), \
                "symbols 数组元素应为字符串"
            # ma_graph_strategy.json 的 QuoteInputNode code 是 ["sz.900005"]
            assert 'sz.900005' in target['symbols'], \
                f"symbols 应包含 QuoteInputNode 配置的 code，实际为 {target['symbols']}"
        finally:
            api_cleanup_strategy(auth_token, pools_name)

    @pytest.mark.timeout(600)
    def test_run_all_script(self, auth_token, is_backtest):
        """批量回测所有策略脚本，验证回测结果"""
        if not is_backtest:
            pytest.skip("批量回测仅在回测模式下运行")

        kwargs = self._auth_kwargs(auth_token)

        # ETF_Momentum.json 依赖 5m ETF 数据，stock_hist_sim 模式不生成，跳过验证
        # ml.json 的 XGBoost 节点引用 production/test_xgb_business-XGBoost.json，而
        # multipart /backtest 会按 production/{策略 name}-{节点 label}.json 校验模型路径，
        # 它的 name 是「ML稳定性测试」，于是直接 400（禁止跨策略引用）。
        # 该策略的回测覆盖在 test_stability.py（JSON 路径，6 组 × 10 次复现性对比），
        # 这里跳过；修好 modelFile 之前不要把它放回来。
        skip_scripts = ['ml.json', 'ETF_Momentum.json']
        script_dir = './script'
        # 目录里除了策略 JSON 还混着 .py / .csv / .png，必须按后缀过滤：
        # 直接 json.load 一个非 JSON 文件会抛 JSONDecodeError/UnicodeDecodeError，
        # 且 os.listdir 的返回顺序不保证稳定（ext4 dir_index 按哈希排序）。
        script_files = sorted(
            f for f in os.listdir(script_dir) if f.lower().endswith('.json')
        )
        assert script_files, f"{script_dir} 下没有可回测的策略 JSON"

        for item_name in script_files:
            if item_name in skip_scripts:
                continue

            item_path = os.path.join(script_dir, item_name)
            print('run script:', item_name)
            script = self.load_script(item_path)
            if 'nodes' not in script:
                print(f'skip non-strategy json: {item_name}')
                continue

            # 模型节点按 {db_path}/models/<modelFile> 解析，文件缺失会让 InitStrategy
            # 直接 500。这里按需补齐仓库内置模型，已存在的文件不覆盖。
            model_states = ensure_script_models(script, item_name)
            missing = sorted(p for p, s in model_states.items() if s == 'missing')
            assert not missing, (
                f"{item_name} 引用的模型在服务端 models/ 下不存在，测试侧也没有种子模型: "
                f"{missing}（可先 multipart deploy 对应策略，或补充 tool.MODEL_SEEDS）"
            )

            script_json = json.dumps(script, ensure_ascii=False)
            headers = {'Authorization': auth_token} if auth_token else {}
            files = {
                "script": ("script.json", script_json.encode("utf-8"), "application/json"),
            }
            response = requests.post(
                f"{BASE_URL}/backtest", files=files,
                headers=headers, verify=VERIFY_SSL, timeout=600,
            )
            data = check_response(response)
            assert isinstance(data, object)

            assert 'buy' in data
            assert len(data['buy']) > 0
            assert 'sell' in data
            assert len(data['sell']) > 0

            assert 'features' in data
            assert len(data['features']) > 0
            features = data['features']
            assert 'sharp' in features

    @pytest.mark.timeout(60)
    def test_tickflow_context_has_quote(self, auth_token, is_backtest):
        """验证 TickFlow 模式下 context 中有 quote 数据，策略能正常执行

        步骤:
        1. 部署 ma_graph_strategy（使用 sz.000001，在 TickFlow pool 中）
        2. 等待 2 个 TickFlow 周期（10s × 2）+ 5s 缓冲
        3. 验证策略正在运行且 epochCount > 0
        4. 验证 DebugNode 输出文件存在且非空
        """
        if is_backtest:
            pytest.skip("回测模式下跳过，仅在 TickFlow/实盘模式下运行")

        name = 'test_quote_context'
        api_cleanup_strategy(auth_token, name)

        script_path = './script/ma_graph_strategy.json'
        script = self.load_script(script_path)
        self._use_real_symbol(script)
        kwargs = self._auth_kwargs(auth_token)

        kwargs['json'] = {'mode': 0, 'name': name, 'script': script}
        resp = requests.post(f"{BASE_URL}/strategy", **kwargs)
        check_response(resp)

        # 等待 2 个 TickFlow 周期（10s × 2）+ 5s 缓冲
        time.sleep(25)

        # 验证策略正在运行
        strategies = self.get_all_strategies(auth_token)
        found = self.find_strategy(strategies, name)
        assert found is not None, "策略应在列表中"
        assert found['running'] is True, "策略应处于运行状态"
        assert found['epochCount'] > 0, f"策略应至少执行 1 个 epoch，实际 {found['epochCount']}"

        # 停止策略以触发 DebugNode 的 Done() 方法写入 CSV
        # （实时/tickflow 模式下 Done() 仅在停止时调用）
        api_stop_strategy(auth_token, name)
        time.sleep(2)  # 等待文件写入

        # 验证 DebugNode 输出文件存在（证明 context 中有 quote 数据，策略图成功执行）
        # DebugNode 输出路径: {database_path}/debug/{strategy}/{label}.csv
        debug_dir = DEBUG_DIR / name
        assert debug_dir.exists(), f"Debug 输出目录不存在: {debug_dir}"
        csv_files = [f for f in os.listdir(debug_dir) if f.endswith('.csv')]
        assert len(csv_files) > 0, f"Debug 输出目录中无 CSV 文件: {debug_dir}"

        api_cleanup_strategy(auth_token, name)

    @pytest.mark.timeout(120)
    def test_tickflow_kbar_aggregation(self, auth_token, is_backtest):
        """验证 TickFlow 模式下 KBar 聚合功能

        步骤:
        1. 部署策略，设置 freq="1m"（1 分钟聚合）
        2. 等待 65s（60s 聚合窗口 + 5s 缓冲）
        3. 验证聚合完成后 epochCount >= 1

        注意: ma_graph_strategy.json 默认 freq="1d"，
        本测试需要策略中 QuoteInputNode 的 freq 参数为 "1m"。
        """
        if is_backtest:
            pytest.skip("回测模式下跳过，仅在 TickFlow/实盘模式下运行")

        name = 'test_kbar_agg'
        api_cleanup_strategy(auth_token, name)

        script_path = './script/ma_graph_strategy.json'
        script = self.load_script(script_path)
        kwargs = self._auth_kwargs(auth_token)

        # 修改 QuoteInputNode 的 freq 为 "1m"，并使用真实标的
        for node in script['nodes']:
            if node.get('data', {}).get('nodeType') == 'input':
                node['data']['params']['freq'] = {'value': '1m'}
                break
        self._use_real_symbol(script)

        kwargs['json'] = {'mode': 0, 'name': name, 'script': script}
        resp = requests.post(f"{BASE_URL}/strategy", **kwargs)
        check_response(resp)

        # 等待聚合窗口（60s + 5s 缓冲）
        time.sleep(65)

        strategies = self.get_all_strategies(auth_token)
        found = self.find_strategy(strategies, name)
        assert found is not None, "策略应在列表中"
        assert found['running'] is True, "策略应处于运行状态"
        assert found['epochCount'] >= 1, f"聚合完成后 epochCount 应 >= 1，实际 {found['epochCount']}"

        api_cleanup_strategy(auth_token, name)

    @pytest.mark.timeout(30)
    def test_delete_nonexistent_no_error(self, auth_token):
        """删除不存在的策略不应返回 500（幂等性）"""
        kwargs = self._auth_kwargs(auth_token)
        kwargs['json'] = {'name': 'nonexistent_strategy_xyz_12345'}
        resp = requests.delete(f"{BASE_URL}/strategy", **kwargs, timeout=10)
        assert resp.status_code in (200, 400, 404), \
            f"删除不存在策略不应返回 500，实际 {resp.status_code}"

    @pytest.mark.timeout(60)
    def test_delete_idempotent(self, auth_token, is_backtest):
        """重复删除同一策略不应报错"""
        if is_backtest:
            pytest.skip("回测模式下不支持策略操作")

        name = 'test_delete_idempotent'
        api_cleanup_strategy(auth_token, name)

        script_path = './script/ma_graph_strategy.json'
        script = self.load_script(script_path)
        kwargs = self._auth_kwargs(auth_token)

        # 部署
        kwargs['json'] = {'mode': 0, 'name': name, 'script': script}
        resp = requests.post(f"{BASE_URL}/strategy", **kwargs, timeout=30)
        check_response(resp)
        time.sleep(2)

        # 第一次删除
        kwargs['json'] = {'name': name}
        resp = requests.delete(f"{BASE_URL}/strategy", **kwargs, timeout=10)
        data = check_response(resp)
        assert data['message'] == 'success'

        # 第二次删除（应幂等，不崩溃）
        time.sleep(1)
        resp = requests.delete(f"{BASE_URL}/strategy", **kwargs, timeout=10)
        assert resp.status_code in (200, 400, 404), \
            f"重复删除不应返回 500，实际 {resp.status_code}"

    @pytest.mark.timeout(60)
    def test_delete_cleanup_isolation(self, auth_token, is_backtest):
        """删除策略 A 不应影响策略 B 的历史记录和运行状态"""
        if is_backtest:
            pytest.skip("回测模式下跳过")

        name_a = 'test_del_iso_a'
        name_b = 'test_del_iso_b'
        api_cleanup_strategy(auth_token, name_a)
        api_cleanup_strategy(auth_token, name_b)

        script_path = './script/ma_graph_strategy.json'
        script = self.load_script(script_path)
        kwargs = self._auth_kwargs(auth_token)

        try:
            # 部署两个策略
            kwargs['json'] = {'mode': 0, 'name': name_a, 'script': script}
            requests.post(f"{BASE_URL}/strategy", **kwargs, timeout=30)
            kwargs['json'] = {'mode': 0, 'name': name_b, 'script': script}
            requests.post(f"{BASE_URL}/strategy", **kwargs, timeout=30)
            time.sleep(3)

            # 删除 A
            kwargs['json'] = {'name': name_a}
            requests.delete(f"{BASE_URL}/strategy", **kwargs, timeout=10)
            time.sleep(1)

            # B 应仍在列表中且正常运行
            strategies = self.get_all_strategies(auth_token)
            found = self.find_strategy(strategies, name_b)
            assert found is not None, "删除 A 不应影响 B"
            assert found['running'] is True, "B 应仍在运行"
        finally:
            api_cleanup_strategy(auth_token, name_a)
            api_cleanup_strategy(auth_token, name_b)


# ============== Multipart 部署（含模型文件 + 跨策略共享校验） ==============

class TestStrategyMultipartDeploy:
    """multipart deploy：策略 JSON + 模型文件上传

    - 正常 multipart deploy 应返回 200
    - 跨策略引用校验：XGBoostNode.modelFile 指向其他策略 → 400 拒绝
    - 不带 multipart 的旧 JSON 部署路径仍然工作（向后兼容）
    """

    DEPLOY_NAME = "test_xgb_deploy"

    def _xgb_strategy(self, name, xgb_label="XGBTestNode", model_file=None):
        expected = f"production/{name}-{xgb_label}.json"
        if model_file is None:
            model_file = expected
        return {
            "id": name, "name": name, "version": 1, "source": "A_hfq",
            "nodes": [
                {"id": "1", "type": "custom", "position": {"x": 0, "y": 0},
                 "data": {"label": "行情", "nodeType": "input",
                          "params": {"code": {"value": ["sz.800001"], "type": "text"},
                                     "freq": {"value": "1d", "type": "select"}}}},
                {"id": "2", "type": "custom", "position": {"x": 200, "y": 0},
                 "data": {"label": "ma5", "nodeType": "function",
                          "params": {"method": {"value": "MA", "type": "select"},
                                     "range": {"value": 5, "type": "number"}}}},
                {"id": "3", "type": "custom", "position": {"x": 400, "y": 0},
                 "data": {"label": xgb_label, "nodeType": "xgboost",
                          "params": {"modelFile": {"value": model_file, "type": "text"},
                                     "features": {"value": "close", "type": "text"},
                                     "objective": {"value": "binary:logistic", "type": "select"},
                                     "num_class": {"value": 2, "type": "number"}}}},
            ],
            "edges": [
                {"id": "e1->2", "source": "1", "target": "2",
                 "sourceHandle": "1-close", "targetHandle": "2", "type": "default"},
                {"id": "e2->3", "source": "2", "target": "3",
                 "sourceHandle": "2", "targetHandle": "3", "type": "default"},
            ],
        }

    def _model_bytes(self):
        model_path = Path(__file__).parent / "ai_test_data" / "xgb_trivial_model.json"
        return model_path.read_bytes()

    def _meta_bytes(self):
        return json.dumps({
            "strategy_id": "xgb_test", "created_at": "2026-08-06T15:30:12",
            "label": {"type": "classification", "period": 5, "threshold": 0.0},
            "objective": "binary:logistic", "num_class": 2,
            "params": {"learning_rate": 0.1, "max_depth": 3}, "features": ["close"],
        }).encode("utf-8")

    def _deploy_multipart(self, auth_token, name, xgb_label="XGBTestNode",
                          model_file=None, include_model_meta=True):
        strategy = self._xgb_strategy(name, xgb_label, model_file)
        files = {
            "script": ("script.json", json.dumps(strategy).encode("utf-8"), "application/json"),
            f"model_{xgb_label}": (f"{xgb_label}.json", self._model_bytes(), "application/json"),
        }
        if include_model_meta:
            files[f"model_{xgb_label}_meta"] = (
                f"{xgb_label}.meta.json", self._meta_bytes(), "application/json"
            )
        headers = {"Authorization": auth_token} if auth_token else {}
        return requests.post(
            f"{BASE_URL}/strategy", files=files, data={"name": name},
            headers=headers, verify=VERIFY_SSL, timeout=60,
        )

    def test_multipart_deploy_succeeds(self, auth_token):
        resp = self._deploy_multipart(auth_token, self.DEPLOY_NAME)
        assert resp.status_code == 200, f"deploy failed: {resp.status_code} {resp.text}"
        assert resp.json()["name"] == self.DEPLOY_NAME
        api_cleanup_strategy(auth_token, self.DEPLOY_NAME)

    def test_cross_strategy_model_file_rejected(self, auth_token):
        resp = self._deploy_multipart(
            auth_token, self.DEPLOY_NAME, "XGBTestNode",
            model_file="production/other_strategy-xgb.json",
        )
        assert resp.status_code == 400, f"应拒绝跨策略引用，实际 {resp.status_code}: {resp.text}"
        body = resp.json()
        assert "不匹配" in body.get("message", "") or "cross" in body.get("message", "").lower()


class TestStrategyDownloadAction:
    """download action：下载策略图 + 关联模型

    - 正常下载返回策略图原文与模型文件
    - 顶层附加字段随策略图一起返回
    - 策略不存在返回 404
    - 路径穿越的 name 被拒绝
    - 中文策略名可下载
    """

    DEPLOY_NAME = "test_xgb_download"
    CN_NAME = "test_下载策略"
    XGB_LABEL = "XGBTestNode"

    def _headers(self, auth_token):
        return {"Authorization": auth_token} if auth_token else {}

    def _deploy_multipart(self, auth_token, name):
        """multipart 部署：带 XGBoost 节点的策略 + 模型文件 + 模型 meta"""
        deployer = TestStrategyMultipartDeploy()
        strategy = deployer._xgb_strategy(name, self.XGB_LABEL)
        files = {
            "script": ("script.json", json.dumps(strategy).encode("utf-8"), "application/json"),
            f"model_{self.XGB_LABEL}": (
                f"{self.XGB_LABEL}.json", deployer._model_bytes(), "application/json"
            ),
            f"model_{self.XGB_LABEL}_meta": (
                f"{self.XGB_LABEL}.meta.json", deployer._meta_bytes(), "application/json"
            ),
        }
        return requests.post(
            f"{BASE_URL}/strategy", files=files, data={"name": name},
            headers=self._headers(auth_token), verify=VERIFY_SSL, timeout=60,
        )

    def _download(self, auth_token, name):
        return requests.post(
            f"{BASE_URL}/strategy",
            json={"action": "download", "name": name},
            headers=self._headers(auth_token),
            verify=VERIFY_SSL,
            timeout=60,
        )

    def test_download_returns_script_and_models(self, auth_token):
        resp = self._deploy_multipart(auth_token, self.DEPLOY_NAME)
        assert resp.status_code == 200, f"deploy failed: {resp.status_code} {resp.text}"

        resp = self._download(auth_token, self.DEPLOY_NAME)
        assert resp.status_code == 200, f"download failed: {resp.status_code} {resp.text}"
        body = resp.json()
        assert body["name"] == self.DEPLOY_NAME
        assert body["script"]["nodes"], "策略图节点为空"

        models = body["models"]
        assert len(models) == 1, f"应有 1 个模型，实际 {len(models)}"
        assert models[0]["label"] == self.XGB_LABEL
        assert models[0].get("model_json"), "模型文件内容为空"
        json.loads(models[0]["model_json"])
        assert models[0].get("meta_json"), "模型 meta 为空"

        api_cleanup_strategy(auth_token, self.DEPLOY_NAME)

    def test_download_keeps_top_level_fields(self, auth_token):
        """顶层附加字段（如 source）随策略图一起下载"""
        resp = self._deploy_multipart(auth_token, self.DEPLOY_NAME)
        assert resp.status_code == 200, f"deploy failed: {resp.status_code} {resp.text}"

        resp = self._download(auth_token, self.DEPLOY_NAME)
        assert resp.status_code == 200, f"download failed: {resp.status_code} {resp.text}"
        body = resp.json()
        assert body["script"].get("source") == "A_hfq", "顶层附加字段丢失"

        api_cleanup_strategy(auth_token, self.DEPLOY_NAME)

    def test_download_unknown_strategy_returns_404(self, auth_token):
        resp = self._download(auth_token, "test_not_exist_strategy")
        assert resp.status_code == 404, f"应返回 404，实际 {resp.status_code}: {resp.text}"

    def test_download_rejects_path_traversal(self, auth_token):
        resp = self._download(auth_token, "../../etc/passwd")
        assert resp.status_code == 400, f"路径穿越应被拒绝，实际 {resp.status_code}: {resp.text}"

    def test_download_supports_chinese_name(self, auth_token):
        resp = self._deploy_multipart(auth_token, self.CN_NAME)
        assert resp.status_code == 200, f"deploy failed: {resp.status_code} {resp.text}"

        resp = self._download(auth_token, self.CN_NAME)
        assert resp.status_code == 200, f"中文策略名下载失败: {resp.status_code} {resp.text}"
        body = resp.json()
        assert body["name"] == self.CN_NAME
        assert body["script"]["nodes"], "策略图节点为空"

        api_cleanup_strategy(auth_token, self.CN_NAME)


# ============== XGBoost 业务层测试 ==============

class TestXGBoostStrategyBusiness:
    """XGBoost 策略业务层测试（区别于 test_xgboost.py 的节点层 E2E）

    目标：验证 multipart deploy + 回测 + 业务结果（metrics）的端到端业务链路。
    避免与 test_xgboost.py::TestXGBoostE2E 重复（后者关心 XGBoostNode 推理正确性）。

    模型来源：ai_test_data/generate_xgb_trivial.py 一次性生成的 1-树 binary 模型。
    策略 JSON：ai_test_data/xgb_trivial_strategy.json（input → MA(5) → XGBoost → Signal → Portfolio → Execution + DebugNode）。
    """

    DEPLOY_NAME = "test_xgb_business"
    XGB_LABEL = "XGBoost"
    SYMBOL = "sz.800001"
    # ai_test_data/ 目录
    DATA_DIR = Path(__file__).parent / "ai_test_data"

    @pytest.fixture(scope="class")
    def deployed(self, auth_token):
        """multipart deploy trivial 模型 + 策略，测试结束自动清理"""
        strategy_path = self.DATA_DIR / "xgb_trivial_strategy.json"
        strategy = json.loads(strategy_path.read_text())
        # 同步 deploy name（策略 JSON 中的 modelFile 必须与 deploy name 一致）
        strategy["id"] = self.DEPLOY_NAME
        strategy["name"] = self.DEPLOY_NAME
        model_file = f"production/{self.DEPLOY_NAME}-{self.XGB_LABEL}.json"

        # meta 用 TestStrategyMultipartDeploy 的 helper（格式符合 XGBoostHandler 校验）
        meta_bytes = TestStrategyMultipartDeploy()._meta_bytes()
        # model 用 generate_xgb_trivial.py 生成的真实 1-树模型
        trivial_model = json.loads(
            (self.DATA_DIR / "xgb_trivial_model.json").read_text())

        files = {
            "script": ("script.json", json.dumps(strategy).encode("utf-8"), "application/json"),
            f"model_{self.XGB_LABEL}": (
                f"{self.XGB_LABEL}.json",
                json.dumps(trivial_model).encode("utf-8"),
                "application/json"),
            f"model_{self.XGB_LABEL}_meta": (
                f"{self.XGB_LABEL}.meta.json", meta_bytes, "application/json"),
        }
        headers = {"Authorization": auth_token}
        resp = requests.post(
            f"{BASE_URL}/strategy", files=files, data={"name": self.DEPLOY_NAME},
            headers=headers, verify=VERIFY_SSL, timeout=60,
        )
        assert resp.status_code == 200, f"deploy 失败: {resp.status_code} {resp.text}"

        yield {"strategy": strategy, "model_file": model_file}

        # 清理
        api_cleanup_strategy(auth_token, self.DEPLOY_NAME)

    @pytest.mark.timeout(120)
    def test_xgb_strategy_backtest_runs(self, auth_token, deployed):
        """部署 XGBoost 策略 + 跑回测 + summary 字段完整且数值合理

        验证业务层（区别于 test_xgboost.py L1 节点层）：
        - HTTP 200
        - summary 包含 sharp/max_drawdown/total_return
        - sharp 有限（非 NaN/inf）
        - max_drawdown >= 0
        - total_return 有限
        - indicator_count > 0（flow._collections 应至少有 R2/sharp 等指标）
        """
        resp = requests.post(
            f"{BASE_URL}/backtest",
            json={"script": json.dumps(deployed["strategy"]), "validate": False},
            headers={"Authorization": auth_token},
            verify=VERIFY_SSL,
            timeout=120,
        )
        assert resp.status_code == 200, f"回测失败: {resp.status_code} {resp.text}"

        data = resp.json()
        summary = data.get("summary", {})
        assert summary, f"summary 为空或缺失, 响应: {list(data.keys())}"

        # 字段完整性
        required = ["sharp", "max_drawdown", "total_return"]
        for key in required:
            assert key in summary, f"summary 缺少 {key}, 实际: {list(summary.keys())}"

        # 数值有限性
        import math
        for key in ["sharp", "total_return"]:
            v = summary[key]
            assert isinstance(v, (int, float)), f"{key} 不是数值: {v}"
            assert math.isfinite(v), f"{key} 非有限: {v}"

        # max_drawdown 非负
        assert summary["max_drawdown"] >= 0, f"max_drawdown 应非负: {summary['max_drawdown']}"

        # 至少有一个 flow indicator（R2/sharp 等）
        assert summary.get("indicator_count", 0) > 0, \
            f"indicator_count 应 > 0, 实际: {summary.get('indicator_count')}"

    @pytest.mark.timeout(120)
    def test_xgb_strategy_debug_node_has_probs(self, auth_token, deployed):
        """DebugNode CSV 中 XGBoost 输出概率范围 [0, 1]"""
        import pandas as pd

        # 跑回测（触发 DebugNode Done() 写 CSV）
        resp = requests.post(
            f"{BASE_URL}/backtest",
            json={"script": json.dumps(deployed["strategy"]), "validate": False},
            headers={"Authorization": auth_token},
            verify=VERIFY_SSL,
            timeout=120,
        )
        assert resp.status_code == 200, f"回测失败: {resp.text}"

        # DebugNode 输出路径: {database_path}/debug/{strategy}/{label}.csv
        csv_path = DEBUG_DIR / self.DEPLOY_NAME / "xgb_debug.csv"
        assert csv_path.exists(), f"Debug CSV 不存在: {csv_path}"

        df = pd.read_csv(csv_path)
        # XGBoostNode 输出：{symbol}.xgb_probs_0
        prob_col = f"{self.SYMBOL}.xgb_probs_0"
        assert prob_col in df.columns, f"CSV 缺少 {prob_col}, 实际列: {list(df.columns)}"

        probs = df[prob_col].astype(float)
        valid = probs.dropna()
        assert len(valid) > 0, f"{prob_col} 全为 NaN，XGBoost 可能未推理"

        # binary:logistic 输出范围 [0, 1]
        assert (valid >= 0).all() and (valid <= 1).all(), \
            f"概率超出 [0, 1]: min={valid.min()}, max={valid.max()}"

        # 概率非退化：不同 bar 应产生不同概率（模型训练域须覆盖推理域）
        import numpy as np
        vals = valid.values
        assert not np.allclose(vals, vals[0]), \
            f"概率恒定为 {vals[0]:.4f}，模型训练域可能未覆盖推理域"


# ============== 配对交易策略业务层测试 ==============

class TestPairTradingStrategy:
    """配对交易策略端到端：价差 → z → 两腿动作 → 成交

    策略图：Input(A) + Input(B) → Spread → Function(ZScore) → Pair → Portfolio → Execution
    数据：node_test_data/generate_node_data.py 生成的合成配对数据 —— 分子腿被推高
          制造偏离，z 越过 entryZ 触发入场，随后回归到 exitZ 以内触发出场。

    覆盖四件事：
      1. 两腿信号永远成对出现（同进同出，不留裸腿）
      2. z 未就绪的预热期不出任何信号
      3. 入场方向与偏离度符号一致（z>0 → 空分子腿），出场只发生在 |z| <= exitZ
      4. 空头腿在回测里真的开出了负仓（成交层，不是只有信号）
    """

    STRATEGY_NAME = "test_pair_trading"
    DEBUG_LABEL = "debug_pair"
    SUMMARY_FILE = Path(__file__).parent / "node_test_data" / "test_data_summary.json"

    @pytest.fixture(scope="class")
    def pair_meta(self):
        with open(self.SUMMARY_FILE) as f:
            return json.load(f)["pair"]

    @pytest.fixture(scope="class")
    def strategy(self, pair_meta):
        """用 strategy_builder 的配对策略工厂组图"""
        from strategy_builder import pair_trading_strategy

        return pair_trading_strategy(
            self.STRATEGY_NAME,
            pair_meta["symbol_a"],
            pair_meta["symbol_b"],
            name="配对交易测试",
            description="两腿偏离阈值入场、回归出场",
            capital=200000,
            backtest={"start": "2024-01-01", "end": "2024-12-31"},
            source="A_hfq",
            method="rolling_regression",
            window=pair_meta["beta_window"],
            z_window=pair_meta["z_window"],
            entry_z=pair_meta["entry_z"],
            exit_z=pair_meta["exit_z"],
            stop_z=pair_meta["stop_z"],
            allow_short=True,
            sizing_method="strength",
            debug_label=self.DEBUG_LABEL,
        )

    @pytest.fixture(scope="class")
    def backtest_result(self, auth_token, strategy):
        """跑回测。测试前先归还资金池，避免实盘策略占满额度导致分配失败。"""
        from tool import reclaim_capital

        reclaim_capital(auth_token)
        resp = requests.post(
            f"{BASE_URL}/backtest",
            json={"script": json.dumps(strategy), "validate": False},
            headers={"Authorization": auth_token},
            verify=VERIFY_SSL,
            timeout=300,
        )
        assert resp.status_code == 200, f"回测失败: {resp.status_code} {resp.text[:300]}"
        return resp.json()

    def _signal_columns(self, pair_meta):
        import pandas as pd

        csv_path = DEBUG_DIR / self.STRATEGY_NAME / f"{self.DEBUG_LABEL}.csv"
        assert csv_path.exists(), f"Debug CSV 不存在: {csv_path}"
        df = pd.read_csv(csv_path)
        col_a = f"{pair_meta['symbol_a']}.signal"
        col_b = f"{pair_meta['symbol_b']}.signal"
        assert col_a in df.columns, f"CSV 缺少 {col_a}，实际列: {list(df.columns)}"
        assert col_b in df.columns, f"CSV 缺少 {col_b}，实际列: {list(df.columns)}"
        return df, col_a, col_b

    def test_backtest_runs(self, backtest_result):
        """回测返回完整 summary"""
        summary = backtest_result.get("summary", {})
        assert summary, f"summary 缺失，响应键: {list(backtest_result.keys())}"
        for key in ["buy_count", "sell_count", "sharp", "max_drawdown", "total_return"]:
            assert key in summary, f"summary 缺少 {key}，实际: {list(summary.keys())}"
        assert summary["max_drawdown"] >= 0, f"max_drawdown 应非负: {summary['max_drawdown']}"

    def test_signals_are_paired(self, backtest_result, pair_meta):
        """两腿信号必须成对：要么都是 0，要么方向相反（不留裸腿）"""
        import pandas as pd

        df, col_a, col_b = self._signal_columns(pair_meta)
        sig_a = pd.to_numeric(df[col_a], errors="coerce").fillna(0).to_numpy()
        sig_b = pd.to_numeric(df[col_b], errors="coerce").fillna(0).to_numpy()
        assert len(sig_a) == len(sig_b)

        for i in range(len(sig_a)):
            assert sig_a[i] == 0 or sig_b[i] == 0 or sig_a[i] != sig_b[i], (
                f"bar {i}: 两腿信号应同时为 0 或方向相反，"
                f"实际 A={sig_a[i]} B={sig_b[i]}")
            assert sig_a[i] in (-1.0, 0.0, 1.0), f"bar {i}: 非法信号值 {sig_a[i]}"
            assert sig_b[i] in (-1.0, 0.0, 1.0), f"bar {i}: 非法信号值 {sig_b[i]}"

    def test_no_signal_before_z_ready(self, backtest_result, pair_meta):
        """预热期（β 窗口 + z 窗口攒满之前）不出任何信号"""
        import pandas as pd

        df, col_a, col_b = self._signal_columns(pair_meta)
        sig_a = pd.to_numeric(df[col_a], errors="coerce").fillna(0).to_numpy()
        sig_b = pd.to_numeric(df[col_b], errors="coerce").fillna(0).to_numpy()

        import numpy as np

        warmup = pair_meta["beta_window"] + pair_meta["z_window"] - 1
        warmup = min(warmup, len(sig_a))
        assert np.all(sig_a[:warmup] == 0), "预热期出现了买入/卖出信号"
        assert np.all(sig_b[:warmup] == 0), "预热期出现了买入/卖出信号"

    def test_entry_direction_follows_z(self, backtest_result, pair_meta):
        """入场方向跟随偏离度符号；出场只发生在 |z| <= exitZ

        z > 0 → 分子腿偏贵 → 空分子腿、多分母腿（A=-1, B=+1）
        z < 0 → 反之（A=+1, B=-1）

        signal 是目标持仓方向（+1 持多 / -1 持空 / 0 空仓），持仓期间保持不变。
        因此只在状态跳变 bar（动作 bar）上判定：
          0 → ±1  开仓：|z| >= entryZ，方向由 z 符号决定
          ±1 → 0  平仓：|z| <= exitZ 或 >= stopZ
          不变     空仓或持仓中，不产生动作
        """
        import pandas as pd

        df, col_a, col_b = self._signal_columns(pair_meta)
        sig_a = pd.to_numeric(df[col_a], errors="coerce").fillna(0).to_numpy()
        sig_b = pd.to_numeric(df[col_b], errors="coerce").fillna(0).to_numpy()
        z_ref = pair_meta["reference"]["z"]

        n = min(len(sig_a), len(sig_b), len(z_ref))
        entries, exits, holds = 0, 0, 0
        prev_a = prev_b = 0.0
        for i in range(n):
            a, b = sig_a[i], sig_b[i]
            z = z_ref[i]
            changed = (a != prev_a) or (b != prev_b)
            if z != z:  # NaN：z 未就绪
                assert not changed, (
                    f"bar {i}: z 未就绪却出现信号跳变 A={a:+.0f}/B={b:+.0f}")
            elif not changed:
                # 无动作 bar：空仓（0/0）或持仓中（方向保持）
                assert (a == 0 and b == 0) or (abs(a) == 1 and abs(b) == 1 and a == -b), (
                    f"bar {i}: 非法信号组合 A={a:+.0f} B={b:+.0f}")
                if a != 0:
                    holds += 1
            else:
                # 动作 bar：两腿方向必须相反
                assert a == -b, (
                    f"bar {i}: 动作 bar 两腿方向必须相反，实际 A={a:+.0f} B={b:+.0f}")
                az = abs(z)
                if a != 0:
                    # 开仓：|z| 越过 entryZ，方向由偏离度符号决定
                    assert az >= pair_meta["entry_z"], (
                        f"bar {i}: 开仓时 |z|={az:.3f} < entryZ({pair_meta['entry_z']})")
                    expect_a = -1 if z > 0 else 1
                    assert a == expect_a and b == -expect_a, (
                        f"bar {i}: z={z:.3f} 入场方向应为 A={expect_a:+d}/B={-expect_a:+d}，"
                        f"实际 A={a:+.0f}/B={b:+.0f}")
                    entries += 1
                else:
                    # 平仓：|z| 回落到 exitZ 以内，或触发 stopZ 止损
                    assert az <= pair_meta["exit_z"] or az >= pair_meta["stop_z"], (
                        f"bar {i}: 平仓时 |z|={az:.3f}，既不在 exitZ({pair_meta['exit_z']}) "
                        f"以内也不在 stopZ({pair_meta['stop_z']}) 上")
                    exits += 1
            prev_a, prev_b = a, b

        assert entries > 0, "整段回测没有出现过入场信号"
        assert exits > 0, "整段回测没有出现过出场信号"
        assert holds > 0, "整段回测没有出现过持仓中的死区 bar"

    def test_short_leg_opens_negative_position(self, backtest_result, pair_meta, is_backtest):
        """成交层：空头腿真的开出负仓，且最终平掉

        回测结果的 buy/sell 不区分平多与开空，靠持仓符号判断：
        把成交按时间回放，净持仓出现负数即为空头开仓。

        仅历史回测模式可断言成交：tickflow/实盘模式下服务端没有历史回测上下文
        （CreateMultiContext 返回 runId=0），回测不会回放任何 K 线，buy/sell 恒为空。
        """
        if not is_backtest:
            pytest.skip("仅历史回测模式执行：tickflow/实盘模式下无历史回测上下文，成交恒为空")

        sym_a = pair_meta["symbol_a"]
        sym_b = pair_meta["symbol_b"]

        # /v0/backtest 的 buy/sell 每条是 [symbol, time, quantity, price]（与前端
        # app/src/lib/tools/backtest.ts 的解构口径一致）
        trades = []
        for symbol, ts, qty, _price in backtest_result.get("buy", []):
            trades.append((ts, symbol, qty, +1))
        for symbol, ts, qty, _price in backtest_result.get("sell", []):
            trades.append((ts, symbol, qty, -1))
        trades.sort(key=lambda x: x[0])

        position = {sym_a: 0, sym_b: 0}
        min_position = {sym_a: 0, sym_b: 0}
        for _, symbol, qty, sign in trades:
            if symbol not in position:
                continue
            position[symbol] += sign * qty
            min_position[symbol] = min(min_position[symbol], position[symbol])

        assert min_position[sym_a] < 0 or min_position[sym_b] < 0, (
            f"没有任何一条腿开出过负仓（持仓轨迹 {position}），"
            "说明回测成交链路没有接通融券卖出")

        # 两腿最终都要回到 0（配对平仓）
        assert position[sym_a] == 0 and position[sym_b] == 0, (
            f"回测结束时仍有未平仓位: A={position[sym_a]} B={position[sym_b]}")


@pytest.mark.usefixtures("auth_token")
class TestTargetPositionSemantics:
    """目标方向（target position）语义端到端测试。

    信号语义：buy 命中 → 目标 +1；sell 命中 → 目标 -1；都不命中 → 目标 0。
    数据 sz.900003 先涨后跌，由 metric_test_data/rise_fall_strategy.json 带入导入清单。
    反手预期：bar N 平多，bar N+1 才开空（reversal_mode=two_bar）。
    """

    SYMBOL = "sz.900003"
    DEBUG_LABEL = "debug_target"
    BACKTEST = {"start": "2023-01-01", "end": "2023-04-01"}

    @pytest.fixture(autouse=True)
    def _backtest_only(self, is_backtest):
        if not is_backtest:
            pytest.skip("目标方向语义通过历史回测验证，tickflow/实盘模式跳过")

    def _build(self, strategy_id, *, buy, sell, allow_short,
               reversal_mode="two_bar", cooldown_bars=None):
        from strategy_builder import StrategyBuilder

        builder = (StrategyBuilder(
            strategy_id, f"目标方向_{strategy_id}",
            description="目标方向语义测试",
            capital=500000,
            backtest=self.BACKTEST,
            source="A_hfq",
            margin={"allowShort": allow_short},
            reversal_mode=reversal_mode,
        )
            .input("1", symbol=self.SYMBOL)
            .signal("2", self.SYMBOL, buy=buy, sell=sell,
                    allow_short=allow_short)
            .portfolio("3", position_ratio=1.0, allow_short=allow_short,
                       sizing_method="equal")
            .debug("6", self.DEBUG_LABEL)
            .execution("4"))

        builder.connect("1", "2", prop="close")
        builder.connect("2", "3")
        builder.connect("2", "6")
        if cooldown_bars is None:
            builder.connect("3", "4")
        else:
            # 风控保护节点：固定百分比止损 + 平仓后冷却
            # cooldown_bars 根 bar 内不允许该标的重新开仓
            builder.protection(
                "5",
                stop_loss={"enabled": True, "percent": 0.005},
                cooldown_bars=cooldown_bars)
            builder.connect("3", "5")
            builder.connect("5", "4")
        return builder.build()

    def _post(self, strategy, auth_token):
        from tool import reclaim_capital

        reclaim_capital(auth_token)
        return requests.post(
            f"{BASE_URL}/backtest",
            json={"script": json.dumps(strategy), "validate": False},
            headers={"Authorization": auth_token},
            verify=VERIFY_SSL,
            timeout=300,
        )

    def _run(self, strategy, auth_token):
        resp = self._post(strategy, auth_token)
        assert resp.status_code == 200, f"回测失败: {resp.status_code} {resp.text[:300]}"
        return resp.json()

    def _position_track(self, result):
        """按时间回放成交，返回每笔成交前后的持仓。

        /v0/backtest 的 buy/sell 每条是 [symbol, time, quantity, price]。
        买入加仓、卖出减仓，pre/post 为成交前后持仓。
        """
        events = []
        for side in ("buy", "sell"):
            for symbol, ts, qty, _price in result.get(side, []):
                if symbol != self.SYMBOL:
                    continue
                events.append((int(ts), side, int(qty)))
        events.sort()

        position = 0
        track = []
        for ts, side, qty in events:
            pre = position
            position += qty if side == "buy" else -qty
            track.append({"ts": ts, "side": side, "qty": qty,
                          "pre": pre, "post": position})
        return track, position

    def _signal_series(self, strategy_id):
        import pandas as pd

        csv_path = DEBUG_DIR / strategy_id / f"{self.DEBUG_LABEL}.csv"
        assert csv_path.exists(), f"Debug CSV 不存在: {csv_path}"
        df = pd.read_csv(csv_path)
        column = f"{self.SYMBOL}.signal"
        assert column in df.columns, (
            f"Debug CSV 缺少 {column}，实际列: {list(df.columns)}")
        return df, pd.to_numeric(df[column], errors="coerce").fillna(0)

    def test_target_zero_closes_position(self, auth_token):
        """buy 条件失效后目标变 0，已有多头被全额平掉。"""
        strategy = self._build(
            "test_tp_zero_close",
            buy="close[t] > close[t-1]", sell="false", allow_short=False)
        result = self._run(strategy, auth_token)
        track, final = self._position_track(result)

        buys = [e for e in track if e["side"] == "buy"]
        sells = [e for e in track if e["side"] == "sell"]
        assert buys, "应出现开多成交"
        assert sells, "目标归零后应出现平多成交"
        assert sells[0]["ts"] > buys[0]["ts"]
        assert sells[0]["pre"] > 0 and sells[0]["qty"] == sells[0]["pre"], (
            f"平多应全额成交：卖出 {sells[0]['qty']}，持仓 {sells[0]['pre']}")
        assert sells[0]["post"] == 0, f"平多后持仓应归零，实际 {sells[0]['post']}"
        assert all(e["post"] >= 0 for e in track), (
            "sell 表达式为 false 且未开做空，持仓不应为负")
        assert final >= 0

    def test_reversal_two_bar(self, auth_token):
        """目标从 +1 变 -1：本 bar 只平多，下一 bar 才开空。"""
        strategy_id = "test_tp_two_bar"
        strategy = self._build(
            strategy_id,
            buy="close[t] > close[t-1]", sell="close[t] < close[t-1]",
            allow_short=True)
        result = self._run(strategy, auth_token)
        track, _ = self._position_track(result)

        _, signals = self._signal_series(strategy_id)
        if not (signals == -1).any():
            pytest.skip(
                "sz.900003 的目标持空被降级（不在 margin_stock 名单）："
                "停服后执行 python3 test/prepare.py margin_stock "
                "--symbols sz.900003，再启动服务重跑")

        assert any(e["side"] == "buy" for e in track), "应出现开多成交"
        close_idx = next(
            (i for i, e in enumerate(track)
             if e["side"] == "sell" and e["pre"] > 0), None)
        assert close_idx is not None, "反手时应出现平多成交"
        close = track[close_idx]
        assert close["qty"] == close["pre"] and close["post"] == 0, (
            f"平多应全额成交并归零，实际卖 {close['qty']} 持 {close['pre']}")

        open_idx = next(
            (i for i in range(close_idx + 1, len(track))
             if track[i]["side"] == "sell" and track[i]["pre"] == 0), None)
        assert open_idx is not None, "平多后应出现开空成交"
        open_short = track[open_idx]
        assert open_short["ts"] > close["ts"], (
            f"平多 {close['ts']} 与开空 {open_short['ts']} 应在不同 bar")
        assert open_short["post"] < 0, (
            f"开空后持仓应为负，实际 {open_short['post']}")

    def test_allow_short_false_degrades_target_short(self, auth_token):
        """allowShort=false 时目标 -1 降级为 0：只平多，不开空。"""
        strategy_id = "test_tp_no_short"
        strategy = self._build(
            strategy_id,
            buy="close[t] > close[t-1]", sell="close[t] < close[t-1]",
            allow_short=False)
        result = self._run(strategy, auth_token)
        track, final = self._position_track(result)

        _, signals = self._signal_series(strategy_id)
        assert not (signals == -1).any(), (
            "allowShort=false 时目标持空应降级为 0，信号序列不应出现 -1")
        assert (signals == 1).any(), "上涨段应出现目标 +1"

        assert any(e["side"] == "buy" for e in track), "应出现开多成交"
        assert all(e["post"] >= 0 for e in track), (
            "allowShort=false 时空头持仓应始终为 0")
        assert final >= 0
        for e in track:
            if e["side"] == "sell":
                assert e["pre"] > 0 and e["qty"] == e["pre"] and e["post"] == 0, (
                    f"卖出只能是全额平多，实际 pre={e['pre']} qty={e['qty']} "
                    f"post={e['post']}")

    def test_same_bar_reversal_rejected(self, auth_token):
        """reversal_mode=same_bar 未实现，策略初始化应失败。"""
        strategy = self._build(
            "test_tp_same_bar",
            buy="true", sell="false", allow_short=True,
            reversal_mode="same_bar")
        resp = self._post(strategy, auth_token)
        assert resp.status_code != 200, (
            "reversal_mode=same_bar 未实现，策略初始化应失败，"
            f"实际 HTTP {resp.status_code}: {resp.text[:300]}")
        assert resp.text.strip(), "失败响应应包含错误信息"

    def test_cooldown_delays_reentry(self, auth_token):
        """止损平仓后 cooldown_bars 内不重新开仓。"""
        import pandas as pd

        strategy_id = "test_tp_cooldown"
        cooldown_bars = 3
        strategy = self._build(
            strategy_id,
            buy="true", sell="false", allow_short=False,
            cooldown_bars=cooldown_bars)
        result = self._run(strategy, auth_token)
        track, _ = self._position_track(result)

        df, _ = self._signal_series(strategy_id)
        stamps = pd.to_datetime(df["datetime"])
        bar_index = {int(ts.timestamp()): i for i, ts in enumerate(stamps)}

        gaps = []
        for i, event in enumerate(track):
            if event["side"] != "sell":
                continue
            nxt = next((e for e in track[i + 1:] if e["side"] == "buy"), None)
            if nxt is None:
                continue
            sell_bar = bar_index.get(event["ts"])
            buy_bar = bar_index.get(nxt["ts"])
            if sell_bar is None or buy_bar is None:
                continue
            gaps.append(buy_bar - sell_bar)

        assert gaps, "应至少出现一次止损平仓后的重新开仓"
        assert min(gaps) >= cooldown_bars, (
            f"冷却 {cooldown_bars} 根 bar 内不应重开，实际间隔 {gaps}")
