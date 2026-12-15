use std::path::{Path, PathBuf};

use serde::Deserialize;

use crate::error::ConfigError;

const SYSTEM_CONFIG_PATH: &str = "/etc/netscope/config.toml";

/// Resolved client paths for connecting to `netscoped`'s SQLite DB and UDS IPC socket.
///
/// Both fields default strictly to `None` so missing configuration fails fast instead of
/// guessing paths.
#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct ClientConfig {
    pub database_path: Option<PathBuf>,
    pub socket_path: Option<PathBuf>,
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
    /// Resolves config in daemon priority order, then applies explicit CLI path overrides.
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

fn user_config_path() -> Option<PathBuf> {
    if let Some(xdg) = std::env::var_os("XDG_CONFIG_HOME").filter(|v| !v.is_empty()) {
        return Some(PathBuf::from(xdg).join("netscope/config.toml"));
    }

    std::env::var_os("HOME")
        .filter(|h| !h.is_empty())
        .map(|home| PathBuf::from(home).join(".config/netscope/config.toml"))
}

#[cfg(test)]
mod tests {
    use super::*;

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
        cfg.apply_toml_str(sample, Path::new("netscope.dev.toml"))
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
}
