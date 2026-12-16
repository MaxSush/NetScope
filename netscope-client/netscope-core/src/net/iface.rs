use std::collections::HashMap;
use std::collections::hash_map::Entry;

/// Resolves Linux interface indices (`ifindex`) from `FLOW_DELTA` into names (`enp0s3`, `lo`).
#[derive(Debug, Default, Clone)]
pub struct InterfaceResolver {
    cache: HashMap<u32, String>,
}

impl InterfaceResolver {
    pub fn new() -> Self {
        Self::default()
    }

    /// Resolves `ifindex` using an internal cache and OS `if_indextoname`.
    /// Returns `None` for `ifindex == 0` or unknown indices.
    pub fn resolve(&mut self, ifindex: u32) -> Option<&str> {
        if ifindex == 0 {
            return None;
        }

        match self.cache.entry(ifindex) {
            Entry::Occupied(entry) => Some(entry.into_mut().as_str()),
            Entry::Vacant(entry) => {
                let name = lookup_os_interface_name(ifindex)?;
                Some(entry.insert(name).as_str())
            }
        }
    }

    /// Pre-populates or overrides an interface mapping (useful for tests).
    pub fn insert(&mut self, ifindex: u32, name: String) {
        if ifindex != 0 && !name.is_empty() {
            self.cache.insert(ifindex, name);
        }
    }
}

#[cfg(target_os = "linux")]
fn lookup_os_interface_name(ifindex: u32) -> Option<String> {
    use std::ffi::CStr;

    let mut buf: [libc::c_char; libc::IF_NAMESIZE] = [0; libc::IF_NAMESIZE];
    // SAFETY: `if_indextoname` writes at most `IF_NAMESIZE` NUL-terminated bytes into `buf`
    // and returns a null pointer on failure without storing `buf`.
    let ptr = unsafe { libc::if_indextoname(ifindex, buf.as_mut_ptr()) };
    if ptr.is_null() {
        return None;
    }

    // SAFETY: `ptr` is non-null, so `if_indextoname` wrote a valid NUL-terminated string into `buf`.
    let name = unsafe { CStr::from_ptr(buf.as_ptr()) }
        .to_string_lossy()
        .into_owned();
    (!name.is_empty()).then_some(name)
}

#[cfg(not(target_os = "linux"))]
fn lookup_os_interface_name(_ifindex: u32) -> Option<String> {
    None
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn zero_and_unknown_indices_return_none() {
        let mut resolver = InterfaceResolver::new();
        assert_eq!(resolver.resolve(0), None);
        assert_eq!(resolver.resolve(u32::MAX), None);
    }

    #[test]
    fn caches_inserted_names() {
        let mut resolver = InterfaceResolver::new();
        resolver.insert(2, String::from("enp0s3"));
        assert_eq!(resolver.resolve(2), Some("enp0s3"));
    }

    #[cfg(target_os = "linux")]
    #[test]
    fn linux_loopback_resolves_when_present() {
        let mut resolver = InterfaceResolver::new();
        if let Some(name) = resolver.resolve(1) {
            assert!(!name.is_empty());
        }
    }
}
