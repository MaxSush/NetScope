/// Returns the calling process's effective UID (`geteuid()` on Unix, `0` elsewhere).
pub fn current_euid() -> u32 {
    #[cfg(unix)]
    {
        // SAFETY: `geteuid()` has no preconditions and always succeeds.
        unsafe { libc::geteuid() }
    }
    #[cfg(not(unix))]
    {
        0
    }
}

/// Resolves a numeric UID to its local OS username via `getpwuid_r` on Unix.
pub fn resolve_username(uid: u32) -> Option<String> {
    #[cfg(unix)]
    {
        let mut pwd = std::mem::MaybeUninit::<libc::passwd>::zeroed();
        let mut buf = vec![0u8; 4096];
        let mut result: *mut libc::passwd = std::ptr::null_mut();

        loop {
            // SAFETY: `pwd`, `buf`, and `result` point to valid initialized/allocated memory
            // for the duration of `getpwuid_r`.
            let rc = unsafe {
                libc::getpwuid_r(
                    uid,
                    pwd.as_mut_ptr(),
                    buf.as_mut_ptr().cast::<libc::c_char>(),
                    buf.len(),
                    &mut result,
                )
            };
            if rc == 0 {
                if result.is_null() {
                    return None;
                }
                // SAFETY: `result` is non-null, initialized by `getpwuid_r`, and `pw_name`
                // points into `buf` as a NUL-terminated C string.
                let cstr = unsafe { std::ffi::CStr::from_ptr((*result).pw_name) };
                return Some(cstr.to_string_lossy().into_owned());
            }
            if rc == libc::ERANGE && buf.len() < 65_536 {
                buf.resize(buf.len() * 2, 0);
                continue;
            }
            return None;
        }
    }
    #[cfg(not(unix))]
    {
        let _ = uid;
        None
    }
}

/// Formats session isolation scope for display (`System (root/admin)` vs `User (<name>/<uid>)`).
pub fn format_session_scope(is_admin: bool, uid: u32) -> String {
    if is_admin {
        String::from("System (root/admin)")
    } else if let Some(name) = resolve_username(uid) {
        format!("User ({name}/{uid})")
    } else {
        format!("User ({uid})")
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn formats_admin_and_user_scopes() {
        assert_eq!(format_session_scope(true, 0), "System (root/admin)");
        let u = format_session_scope(false, current_euid());
        assert!(u.starts_with("User ("));
        assert!(u.ends_with(')'));
    }
}
