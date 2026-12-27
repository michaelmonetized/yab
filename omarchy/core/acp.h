// Official Agent Client Protocol (ACP) discovery and JSON-RPC 2.0 stdio runtime.
// Pure C++20 + POSIX with no CEF dependency so qi-tests can exercise everything directly.
#pragma once

#include "config.h"
#include "mini_json.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace qi {

inline constexpr size_t kMaxAcpRpcLineBytes = 4 * 1024 * 1024;
inline constexpr size_t kMaxAcpOutgoingRpcBytes = 2 * 1024 * 1024;
inline constexpr size_t kMaxAcpPromptTextBytes = 256 * 1024;
inline constexpr size_t kMaxAcpPageContextBytes = 512 * 1024;
inline constexpr size_t kMaxAcpFullPromptBytes = 768 * 1024;
inline constexpr size_t kMaxAcpPendingPermissions = 32;
inline constexpr size_t kMaxAcpPendingOps = 64;

struct AcpOption {
  std::string value;
  std::string name;
  std::string description;
  std::string group;
};

struct AcpHarness {
  std::string id;
  std::string name;
  std::string registry_id;
  bool installed = false;
  std::string transport;        // "native", "npx", "bunx", "custom"
  std::string command;          // executable path to spawn
  std::vector<std::string> args;
  std::string command_display;  // human-readable command summary
  std::string source_path;      // resolved CLI/binary path on disk
  std::string auth_hint;        // concise login instruction if auth is required
};

enum class AcpEffortMode {
  None,
  ConfigOption,        // standard ACP session/set_config_option (category: thought_level)
  BracketModelId,      // session/set_model with "<model>[<effort>]"
  MetaReasoningEffort, // session/set_model with _meta.reasoningEffort
};

struct AcpSessionState {
  std::string harness_id;
  std::string harness_name;
  std::string status = "idle";  // "idle", "connecting", "ready", "auth_required", "error"
  std::string error;
  std::string auth_hint;
  std::string agent_name;
  std::string agent_version;
  std::string session_id;

  std::string model_config_id;
  std::string current_model;
  std::vector<AcpOption> models;

  std::string effort_config_id;
  std::string effort_label = "Effort";
  std::string current_effort;
  std::vector<AcpOption> efforts;
  AcpEffortMode effort_mode = AcpEffortMode::None;

  bool busy = false;
};

struct AcpDiscoveryEnv {
  std::string home_dir;
  std::string path_env;
  std::string mise_installs_dir;
};

// Pure helpers (unit-tested in qi-tests).
std::string ResolveInstalledExecutable(const std::string& bin_name,
                                       const AcpDiscoveryEnv* env_override = nullptr);
std::vector<AcpHarness> DiscoverAcpHarnesses(const Config& cfg,
                                             const AcpDiscoveryEnv* env_override = nullptr);
bool ParseShellArgs(const std::string& raw,
                    std::vector<std::string>* out,
                    std::string* error_out = nullptr);
std::vector<std::string> SplitShellArgs(const std::string& raw);
std::vector<std::string> BuildAcpChildEnv(char* const* parent_env, const std::string& child_path);
void ParseAcpSessionCapabilities(const JsonValue& result, AcpSessionState* state);
std::string ExtractAcpRpcError(const JsonValue& err_obj);
bool LooksLikeAcpAuthError(int64_t code, const std::string& message);

std::string AcpHarnessToJson(const AcpHarness& h);
std::string AcpSessionStateToJson(const AcpSessionState& s);
std::string AcpSnapshotToJson(const std::vector<AcpHarness>& harnesses,
                              const AcpSessionState& session);

struct AcpCallbacks {
  std::function<void(const std::string& snapshot_json)> on_state;
  std::function<void(const std::string& req_id, const std::string& delta)> on_delta;
  std::function<void(const std::string& req_id, const std::string& delta)> on_thought;
  std::function<void(const std::string& req_id, const std::string& tool_json)> on_tool;
  std::function<void(const std::string& req_id, const std::string& perm_json)> on_permission;
  std::function<void(const std::string& req_id,
                     bool ok,
                     const std::string& stop_reason,
                     const std::string& error)>
      on_done;
};

struct AcpHarnessPrefs {
  std::string model;
  std::string effort;
};

// Manages one live official ACP stdio subprocess + session for Qi's Agent panel.
class AcpManager {
 public:
  explicit AcpManager(std::string prefs_path = "", std::string cwd = "");
  ~AcpManager();

  void SetCallbacks(AcpCallbacks cbs);
  void SetWorkDir(const std::string& cwd);
  void SetPrefsPath(const std::string& path);

  // Discovery (fast filesystem check, never spawns subprocesses).
  std::vector<AcpHarness> RefreshHarnesses(const Config& cfg);
  std::string SnapshotJson();
  AcpSessionState SessionSnapshot();

  // Async operations (safe to call from UI thread; emit on_state / streaming callbacks).
  // Note: AcpCallbacks must never synchronously re-enter StopProcess/SelectHarness/Shutdown/ConnectSync.
  bool SelectHarness(const std::string& harness_id,
                     const Config& cfg,
                     bool force_reconnect = false,
                     std::string* error_out = nullptr);
  void EnsureConnected(const Config& cfg);
  bool SetModel(const std::string& model_id, std::string* error_out = nullptr);
  bool SetEffort(const std::string& effort_val, std::string* error_out = nullptr);
  bool NewSession(const Config& cfg, std::string* error_out = nullptr);
  bool SendPrompt(const std::string& req_id,
                  const std::string& user_text,
                  const std::string& page_context,
                  const Config& cfg,
                  std::string* error_out = nullptr);
  void CancelPrompt();
  bool RespondPermission(const std::string& request_id,
                         const std::string& option_id,
                         bool cancelled,
                         std::string* error_out = nullptr);
  void Shutdown();

  // Read-only state helpers for diagnostics and hermetic unit tests.
  size_t PendingPermissionCount();
  int ChildPid();

  // Synchronous helpers useful for tests and scripted verification.
  bool ConnectSync(const AcpHarness& harness,
                   const std::string& desired_model,
                   const std::string& desired_effort,
                   std::string* error_out = nullptr);
  bool SetModelSync(const std::string& model_id, std::string* error_out = nullptr);
  bool SetEffortSync(const std::string& effort_val, std::string* error_out = nullptr);
  bool PromptSync(const std::string& req_id,
                  const std::string& prompt_text,
                  std::string* stop_reason_out = nullptr,
                  std::string* error_out = nullptr);

 private:
  struct PendingRpc {
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    bool ok = false;
    JsonValue result;
    std::string error;
    int64_t error_code = 0;
  };

  struct PendingPermission {
    JsonValue rpc_id;
    std::string req_id;
    std::string session_id;
    uint64_t gen = 0;
    std::set<std::string> allowed_option_ids;
  };

  void LoadPrefsLocked();
  void SavePrefsLocked() const;
  void EmitState();
  bool SpawnProcess(const AcpHarness& harness, std::string* error_out);
  void StopProcess();
  void StopProcessLocked();
  void ReaderLoop(int stdout_fd, int stderr_fd, uint64_t gen);
  bool WriteJsonLine(const JsonValue& msg,
                     uint64_t expected_gen = 0,
                     bool* partial_write_out = nullptr);
  bool CallRpc(const std::string& method,
               const JsonValue& params,
               int timeout_ms,
               JsonValue* out_result,
               std::string* out_error,
               int64_t* out_error_code = nullptr);
  void SendNotification(const std::string& method,
                        const JsonValue& params,
                        uint64_t expected_gen = 0);
  bool SendPermissionReply(const JsonValue& rpc_id,
                           const std::string& option_id,
                           bool cancelled,
                           uint64_t expected_gen);
  void CancelAllPendingPermissions(bool send_cancel_reply);
  void HandleIncomingJson(const JsonValue& msg, uint64_t gen);
  void HandleServerRequest(const JsonValue& msg, uint64_t gen);
  void HandleServerNotification(const JsonValue& msg);
  void ApplyPreferredModelAndEffort(const std::string& pref_model, const std::string& pref_effort);
  void PersistActiveSelectionLocked();
  bool EnqueueOp(std::function<void()> fn);
  bool HasOpCapacity();
  void WorkerLoop();
  std::string BuildChildPathEnv(const AcpHarness& harness) const;
  std::string StderrTail();

  // Strict lock hierarchy (never acquire in reverse order):
  //   shutdown_mu_ (Shutdown only) -> proc_mu_ -> write_mu_ -> mu_ -> rpc_mu_
  //   -> leaf mutexes (PendingRpc::mu, stderr_mu_, cb_mu_, op_mu_).
  std::mutex shutdown_mu_;
  std::mutex proc_mu_;
  std::mutex write_mu_;
  std::mutex mu_;
  std::mutex rpc_mu_;
  std::mutex cb_mu_;
  std::mutex stderr_mu_;
  std::mutex op_mu_;
  std::condition_variable op_cv_;

  std::atomic<bool> stopping_{false};
  std::atomic<bool> prompt_inflight_{false};

  AcpCallbacks cbs_;

  std::string prefs_path_;
  std::string cwd_;
  std::map<std::string, AcpHarnessPrefs> harness_prefs_;

  std::vector<AcpHarness> harnesses_;
  AcpHarness active_harness_;
  AcpSessionState state_;

  int stdin_fd_ = -1;
  int child_pid_ = -1;
  uint64_t gen_ = 0;
  int64_t next_rpc_id_ = 1;

  std::map<int64_t, std::shared_ptr<PendingRpc>> pending_rpcs_;
  std::map<std::string, PendingPermission> pending_perms_;
  int64_t perm_seq_ = 1;

  std::string stderr_tail_;
  std::string active_prompt_req_id_;
  bool active_prompt_cancelled_ = false;

  std::deque<std::function<void()>> op_queue_;

  // Declared last so threads are stopped before any mutex/state is destroyed.
  std::thread reader_thread_;
  std::thread worker_thread_;
};

}  // namespace qi
