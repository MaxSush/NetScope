use std::path::{Path, PathBuf};
use std::time::SystemTime;

use serde::Deserialize;

use crate::error::ConfigError;

const SYSTEM_CONFIG_PATH: &str = "/etc/netscope/netscope-config.toml";
const SYSTEM_RUNTIME_INFO_PATH: &str = "/run/netscope/runtime.toml";

/// Resolved client paths for connecting to `netscoped`'s SQLite DB and UDS IPC socket.
///
/// Both fields default strictly to `None` so missing runtime/config information fails fast instead
/// of guessing paths.
#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct ClientConfig {
    pub database_path: Option<PathBuf>,
    pub socket_path: Option<PathBuf>,
}

#[derive(Debug, Default, Deserialize)]
struct RawRuntimeInfo {
    socket_path: Option<PathBuf>,
    database_path: Option<PathBuf>,
}

#[derive(Debug, Default, Deserialize)]
struct RawTomlConfig {
    general: Option<RawGeneralSection>,
    ipc: Option<RawIpcSection>,
}

#[derive(Debug, Default, Deserialize)]
struct RawGeneralSection {
    database_path: Option<PathBuf>,
}

#[derive(Debug, Default, Deserialize)]
struct RawIpcSection {
    socket_path: Option<PathBuf>,
}

impl ClientConfig {
    /// Discovers daemon paths from `netscoped`'s runtime metadata files (`/run/netscope/runtime.toml`,
    /// `$XDG_RUNTIME_DIR/netscope/runtime.toml`, `$XDG_STATE_HOME` / `~/.local/state/netscope/runtime.toml`),
    /// falling back to `/etc/netscope/netscope-config.toml` and `$XDG_CONFIG_HOME` / `~/.config/netscope/netscope-config.toml`.
    pub fn discover() -> Result<Self, ConfigError> {
        let runtime_owned = default_runtime_info_paths();
        let runtime_refs: Vec<&Path> = runtime_owned.iter().map(PathBuf::as_path).collect();
        let user_cfg = user_config_path();
        Self::discover_from(
            &runtime_refs,
            Path::new(SYSTEM_CONFIG_PATH),
            user_cfg.as_deref(),
        )
    }

    pub fn discover_from(
        runtime_paths: &[&Path],
        system_config: &Path,
        user_config: Option<&Path>,
    ) -> Result<Self, ConfigError> {
        if let Some(rt_cfg) = pick_best_runtime_config(runtime_paths)? {
            return Ok(rt_cfg);
        }

        let mut cfg = Self::default();
        if system_config.exists() {
            cfg.apply_file(system_config)?;
        }
        if let Some(user_path) = user_config.filter(|p| p.exists()) {
            cfg.apply_file(user_path)?;
        }
        Ok(cfg)
    }

    /// Returns the per-user client log file path (`$XDG_STATE_HOME/netscope/netscope-tui.log` or
    /// `$HOME/.local/state/netscope/netscope-tui.log`, with temp-dir fallback if neither is set).
    pub fn default_log_file_path() -> PathBuf {
        default_log_file_path_with(
            std::env::var_os("XDG_STATE_HOME").as_deref(),
            std::env::var_os("HOME").as_deref(),
        )
    }

    /// Resolves config in daemon priority order, then applies explicit path overrides.
    pub fn resolve(
        config_override: Option<&Path>,
        db_override: Option<&Path>,
        socket_override: Option<&Path>,
    ) -> Result<Self, ConfigError> {
        let mut cfg = Self::default();

        let sys_path = Path::new(SYSTEM_CONFIG_PATH);
        if sys_path.exists() {
            cfg.apply_file(sys_path)?;
        }

        if let Some(user_path) = user_config_path().filter(|p| p.exists()) {
            cfg.apply_file(&user_path)?;
        }

        if let Some(override_path) = config_override {
            if !override_path.exists() {
                return Err(ConfigError::NotFound(override_path.to_path_buf()));
            }
            cfg.apply_file(override_path)?;
        }

        if let Some(db) = db_override {
            cfg.database_path = Some(db.to_path_buf());
        }
        if let Some(sock) = socket_override {
            cfg.socket_path = Some(sock.to_path_buf());
        }

        Ok(cfg)
    }

    pub fn require_database_path(&self) -> Result<&Path, ConfigError> {
        self.database_path
            .as_deref()
            .ok_or(ConfigError::MissingDatabasePath)
    }

    pub fn require_socket_path(&self) -> Result<&Path, ConfigError> {
        self.socket_path
            .as_deref()
            .ok_or(ConfigError::MissingSocketPath)
    }

    pub fn apply_file(&mut self, path: &Path) -> Result<(), ConfigError> {
        let text = std::fs::read_to_string(path).map_err(|source| ConfigError::Io {
            path: path.to_path_buf(),
            source,
        })?;
        self.apply_toml_str(&text, path)
    }

    pub(crate) fn apply_toml_str(
        &mut self,
        toml_text: &str,
        path: &Path,
    ) -> Result<(), ConfigError> {
        let parsed: RawTomlConfig =
            toml::from_str(toml_text).map_err(|source| ConfigError::Parse {
                path: path.to_path_buf(),
                source,
            })?;

        if let Some(db_path) = parsed
            .general
            .and_then(|g| g.database_path)
            .filter(|p| !p.as_os_str().is_empty())
        {
            self.database_path = Some(db_path);
        }

        if let Some(sock_path) = parsed
            .ipc
            .and_then(|i| i.socket_path)
            .filter(|p| !p.as_os_str().is_empty())
        {
            self.socket_path = Some(sock_path);
        }

        Ok(())
    }
}

fn pick_best_runtime_config(paths: &[&Path]) -> Result<Option<ClientConfig>, ConfigError> {
    struct Candidate {
        live_socket: bool,
        modified: SystemTime,
        order: usize,
        cfg: ClientConfig,
    }

    let mut best: Option<Candidate> = None;

    for (order, path) in paths.iter().enumerate() {
        if !path.exists() {
            continue;
        }
        let text = std::fs::read_to_string(path).map_err(|source| ConfigError::Io {
            path: (*path).to_path_buf(),
            source,
        })?;
        let parsed: RawRuntimeInfo =
            toml::from_str(&text).map_err(|source| ConfigError::Parse {
                path: (*path).to_path_buf(),
                source,
            })?;

        let cfg = ClientConfig {
            database_path: parsed.database_path.filter(|p| !p.as_os_str().is_empty()),
            socket_path: parsed.socket_path.filter(|p| !p.as_os_str().is_empty()),
        };
        if cfg.socket_path.is_none() && cfg.database_path.is_none() {
            continue;
        }

        let live_socket = cfg.socket_path.as_deref().is_some_and(Path::exists);
        let modified = std::fs::metadata(path)
            .and_then(|m| m.modified())
            .unwrap_or(SystemTime::UNIX_EPOCH);

        let candidate = Candidate {
            live_socket,
            modified,
            order,
            cfg,
        };

        let replace = match &best {
            None => true,
            Some(prev) => {
                (
                    candidate.live_socket,
                    candidate.modified,
                    std::cmp::Reverse(candidate.order),
                ) > (
                    prev.live_socket,
                    prev.modified,
                    std::cmp::Reverse(prev.order),
                )
            }
        };
        if replace {
            best = Some(candidate);
        }
    }

    Ok(best.map(|c| c.cfg))
}

fn default_runtime_info_paths() -> Vec<PathBuf> {
    default_runtime_info_paths_with(
        std::env::var_os("XDG_RUNTIME_DIR").as_deref(),
        std::env::var_os("XDG_STATE_HOME").as_deref(),
        std::env::var_os("HOME").as_deref(),
    )
}

fn default_runtime_info_paths_with(
    xdg_runtime_dir: Option<&std::ffi::OsStr>,
    xdg_state_home: Option<&std::ffi::OsStr>,
    home: Option<&std::ffi::OsStr>,
) -> Vec<PathBuf> {
    let mut paths = vec![PathBuf::from(SYSTEM_RUNTIME_INFO_PATH)];
    if let Some(rt_dir) = xdg_runtime_dir.filter(|v| !v.is_empty()) {
        paths.push(PathBuf::from(rt_dir).join("netscope/runtime.toml"));
    }
    if let Some(state_dir) = netscope_state_dir_with(xdg_state_home, home) {
        paths.push(state_dir.join("runtime.toml"));
    }
    paths
}

fn netscope_state_dir_with(
    xdg_state_home: Option<&std::ffi::OsStr>,
    home: Option<&std::ffi::OsStr>,
) -> Option<PathBuf> {
    if let Some(xdg) = xdg_state_home.filter(|v| !v.is_empty()) {
        return Some(PathBuf::from(xdg).join("netscope"));
    }
    home.filter(|v| !v.is_empty())
        .map(|h| PathBuf::from(h).join(".local/state/netscope"))
}

fn default_log_file_path_with(
    xdg_state_home: Option<&std::ffi::OsStr>,
    home: Option<&std::ffi::OsStr>,
) -> PathBuf {
    netscope_state_dir_with(xdg_state_home, home)
        .unwrap_or_else(std::env::temp_dir)
        .join("netscope-tui.log")
}

fn user_config_path() -> Option<PathBuf> {
    if let Some(xdg) = std::env::var_os("XDG_CONFIG_HOME").filter(|v| !v.is_empty()) {
        return Some(PathBuf::from(xdg).join("netscope/netscope-config.toml"));
    }

    std::env::var_os("HOME")
        .filter(|h| !h.is_empty())
        .map(|home| PathBuf::from(home).join(".config/netscope/netscope-config.toml"))
}

#[cfg(test)]
mod tests {
    use std::ffi::OsStr;
    use std::sync::atomic::{AtomicU64, Ordering};

    use super::*;

    static CONFIG_TEST_ID: AtomicU64 = AtomicU64::new(0);

    #[test]
    fn default_config_is_strictly_none_and_requires_paths() {
        let cfg = ClientConfig::default();
        assert_eq!(cfg.database_path, None);
        assert_eq!(cfg.socket_path, None);
        assert!(matches!(
            cfg.require_database_path(),
            Err(ConfigError::MissingDatabasePath)
        ));
        assert!(matches!(
            cfg.require_socket_path(),
            Err(ConfigError::MissingSocketPath)
        ));
    }

    #[test]
    fn parses_dev_toml_fields_and_ignores_daemon_only_sections() {
        let sample = r#"
            [general]
            database_path = "out/build/linux-debug/app/netscope/netscope.db"
            log_level = "info"

            [flow]
            idle_timeout_secs = 30

            [ipc]
            socket_path = "/tmp/netscope.sock"
            heartbeat_interval_secs = 5
        "#;

        let mut cfg = ClientConfig::default();
        cfg.apply_toml_str(sample, Path::new("netscope-config.dev.toml"))
            .unwrap();

        assert_eq!(
            cfg.database_path,
            Some(PathBuf::from(
                "out/build/linux-debug/app/netscope/netscope.db"
            ))
        );
        assert_eq!(cfg.socket_path, Some(PathBuf::from("/tmp/netscope.sock")));
    }

    #[test]
    fn missing_explicit_config_returns_not_found() {
        let err = ClientConfig::resolve(
            Some(Path::new("/nonexistent/netscope/does_not_exist.toml")),
            None,
            None,
        )
        .unwrap_err();
        assert!(matches!(err, ConfigError::NotFound(_)));
    }

    #[test]
    fn discovers_runtime_info_prefers_live_socket_and_falls_back_to_config() {
        let id = CONFIG_TEST_ID.fetch_add(1, Ordering::Relaxed);
        let dir =
            std::env::temp_dir().join(format!("netscope_cfg_test_{}_{}", std::process::id(), id));
        std::fs::create_dir_all(&dir).unwrap();

        let live_sock = dir.join("live.sock");
        std::fs::write(&live_sock, b"").unwrap();
        let stale_sock = dir.join("stale.sock");

        let rt1 = dir.join("rt1.toml");
        let rt2 = dir.join("rt2.toml");
        std::fs::write(
            &rt1,
            format!(
                "schema_version = 1\ndaemon_pid = 11\ninstance_id = \"13332973055911769412\"\nsocket_path = \"{}\"\ndatabase_path = \"/stale/netscope.db\"\n",
                stale_sock.display()
            ),
        )
            .unwrap();
        std::fs::write(
            &rt2,
            format!(
                "schema_version = 1\ndaemon_pid = 22\ninstance_id = \"13332973055911769413\"\nsocket_path = \"{}\"\ndatabase_path = \"/live/netscope.db\"\n",
                live_sock.display()
            ),
        )
            .unwrap();

        let fallback_cfg = dir.join("fallback.toml");
        std::fs::write(
            &fallback_cfg,
            "[general]\ndatabase_path = \"/cfg/netscope.db\"\n[ipc]\nsocket_path = \"/cfg/netscope.sock\"\n",
        )
            .unwrap();

        let picked =
            ClientConfig::discover_from(&[rt1.as_path(), rt2.as_path()], &fallback_cfg, None)
                .unwrap();
        assert_eq!(picked.socket_path.as_deref(), Some(live_sock.as_path()));
        assert_eq!(
            picked.database_path.as_deref(),
            Some(Path::new("/live/netscope.db"))
        );

        let missing_rt = dir.join("does_not_exist_rt.toml");
        let from_fallback =
            ClientConfig::discover_from(&[missing_rt.as_path()], &fallback_cfg, None).unwrap();
        assert_eq!(
            from_fallback.socket_path.as_deref(),
            Some(Path::new("/cfg/netscope.sock"))
        );
        assert_eq!(
            from_fallback.database_path.as_deref(),
            Some(Path::new("/cfg/netscope.db"))
        );

        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn resolves_default_log_path_under_xdg_state_or_home() {
        assert_eq!(
            default_log_file_path_with(Some(OsStr::new("/tmp/state")), Some(OsStr::new("/home/u"))),
            PathBuf::from("/tmp/state/netscope/netscope-tui.log")
        );
        assert_eq!(
            default_log_file_path_with(None, Some(OsStr::new("/home/u"))),
            PathBuf::from("/home/u/.local/state/netscope/netscope-tui.log")
        );
    }

    #[test]
    fn resolves_user_private_runtime_fallbacks_without_tmp() {
        let paths = default_runtime_info_paths_with(
            Some(OsStr::new("/run/user/1000")),
            None,
            Some(OsStr::new("/home/u")),
        );
        assert_eq!(
            paths,
            vec![
                PathBuf::from("/run/netscope/runtime.toml"),
                PathBuf::from("/run/user/1000/netscope/runtime.toml"),
                PathBuf::from("/home/u/.local/state/netscope/runtime.toml"),
            ]
        );
    }

    #[test]
    fn uses_standardized_netscope_config_filename() {
        assert_eq!(SYSTEM_CONFIG_PATH, "/etc/netscope/netscope-config.toml");
        if let Some(p) = user_config_path() {
            assert_eq!(
                p.file_name().and_then(|s| s.to_str()),
                Some("netscope-config.toml")
            );
        }
    }
}
