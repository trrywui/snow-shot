# 旧版绘图样本

样本来自维护版 `5c3f39623bde26acf425b9825708c159eaf1db8f` 的
`snow_draw_engine_qt/crates/snow-draw-engine/src/session.rs`，不含用户数据。

在独立副本中运行 `document_session_round_trips_and_rejects_invalid_payloads`。
该测试添加两个矩形，再撤销第二个。此时将 `serialize_document_session()` 的原始输出保存为
`pin-session-v17.json`，将 `serialize_document_history()` 的输出保存为
`capture-history-v12.json`。使用旧引擎保留真实的旧版本字段和历史结构。

`snow-shot-legacy-pin-drawing-tests` 和 `snow-shot-legacy-history-drawing-tests`
分别从贴图窗口和截图历史服务载入样本，重做第二个矩形并重新保存，打开后撤销并核对像素。
