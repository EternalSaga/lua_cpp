// Luapp 的 Zed 扩展：语言服务器与调试适配器的启动方式。
//
// 可执行文件按以下顺序查找：
//   1. Zed 设置里的 dap / lsp 覆盖路径（调试适配器由 user_provided 参数给出）；
//   2. worktree 的 PATH（`worktree.which`）；
//   3. 环境变量 `LUAPP_LSP` / `LUAPP_DAP`；
//   4. 直接写 `luapp-lsp` / `luapp-dap`，让 Zed 在自己的 PATH 里试。
//
// 构建产物在仓库的 `build-editor/` 下，安装扩展时把这两个二进制放进 PATH
// （例如 `~/.local/bin`）即可。
use zed_extension_api as zed;

struct LuappExtension;

/// 查找可执行文件：PATH → 环境变量 → 当前 worktree 的 build-editor/。
/// 最后一条是给"就在本仓库里开发"的场景用的，省得先往 PATH 里装。
fn find_binary(worktree: &zed::Worktree, name: &str, env: &str) -> String {
    if let Some(path) = worktree.which(name) {
        return path;
    }
    if let Ok(path) = std::env::var(env) {
        return path;
    }
    let local = format!("{}/build-editor/{}", worktree.root_path(), name);
    if std::path::Path::new(&local).exists() {
        return local;
    }
    if let Ok(home) = std::env::var("HOME") {
        let installed = format!("{}/.local/bin/{}", home, name);
        if std::path::Path::new(&installed).exists() {
            return installed;
        }
    }
    name.to_string()
}

impl zed::Extension for LuappExtension {
    fn new() -> Self {
        Self
    }

    fn language_server_command(
        &mut self,
        _language_server_id: &zed::LanguageServerId,
        worktree: &zed::Worktree,
    ) -> zed::Result<zed::Command> {
        let command = find_binary(worktree, "luapp-lsp", "LUAPP_LSP");
        Ok(zed::Command {
            command,
            args: Vec::new(),
            env: Vec::new(),
        })
    }

    fn get_dap_binary(
        &mut self,
        _adapter_name: String,
        config: zed::DebugTaskDefinition,
        user_provided_debug_adapter_path: Option<String>,
        worktree: &zed::Worktree,
    ) -> zed::Result<zed::DebugAdapterBinary> {
        let command = user_provided_debug_adapter_path
            .unwrap_or_else(|| find_binary(worktree, "luapp-dap", "LUAPP_DAP"));
        let request = zed::serde_json::from_str::<zed::serde_json::Value>(&config.config)
            .ok()
            .and_then(|v| v.get("request").and_then(|r| r.as_str()).map(str::to_owned))
            .unwrap_or_else(|| "launch".to_string());
        let request = if request == "attach" {
            zed::StartDebuggingRequestArgumentsRequest::Attach
        } else {
            zed::StartDebuggingRequestArgumentsRequest::Launch
        };
        Ok(zed::DebugAdapterBinary {
            command: Some(command),
            arguments: Vec::new(),
            envs: Vec::new(),
            cwd: Some(worktree.root_path()),
            connection: None,
            request_args: zed::StartDebuggingRequestArguments {
                configuration: config.config,
                request,
            },
        })
    }

    fn dap_request_kind(
        &mut self,
        _adapter_name: String,
        config: zed::serde_json::Value,
    ) -> zed::Result<zed::StartDebuggingRequestArgumentsRequest> {
        let request = config
            .get("request")
            .and_then(|v| v.as_str())
            .unwrap_or("launch");
        match request {
            "attach" => Ok(zed::StartDebuggingRequestArgumentsRequest::Attach),
            _ => Ok(zed::StartDebuggingRequestArgumentsRequest::Launch),
        }
    }

    fn dap_config_to_scenario(
        &mut self,
        config: zed::DebugConfig,
    ) -> zed::Result<zed::DebugScenario> {
        // New Process Modal 只给出 label/adapter/request/stop_on_entry。
        // 程序路径用 Zed 的任务变量 `$ZED_FILE`，cwd 用 `$ZED_WORKTREE_ROOT`；
        // Zed 在把 configuration 交给适配器之前会做变量替换。
        let request = match config.request {
            zed::DebugRequest::Attach(_) => "attach",
            zed::DebugRequest::Launch(_) => "launch",
        };
        let configuration = zed::serde_json::json!({
            "request": request,
            "program": "$ZED_FILE",
            "cwd": "$ZED_WORKTREE_ROOT",
            "stopOnEntry": config.stop_on_entry.unwrap_or(false),
            "strict": true
        });
        Ok(zed::DebugScenario {
            label: config.label,
            adapter: config.adapter,
            build: None,
            config: configuration.to_string(),
            tcp_connection: None,
        })
    }
}

zed::register_extension!(LuappExtension);
