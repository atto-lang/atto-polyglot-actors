//! Actors compiled from Atto source by atto-source.llvm or atto-source.cranelift
//! (`src/include/atto/native_image.h`), run next to Rust actors.

use crate::sys::native as ffi;
use crate::{check, cstr, status, ActorId, Error, Result, Runtime};
use std::os::unix::ffi::OsStrExt;
use std::path::Path;
use std::ptr;

/// One compiled actor, linked with `native_image_stub.c`. Any number of actors
/// and runtimes can use it.
///
/// Native code is trusted: a crash in it takes this process down.
pub struct NativeImage(*mut ffi::atto_native_image);
// The C side counts references atomically and never changes a described image.
unsafe impl Send for NativeImage {}
unsafe impl Sync for NativeImage {}

impl Drop for NativeImage {
    fn drop(&mut self) {
        unsafe { ffi::atto_native_image_release(self.0) }
    }
}

impl NativeImage {
    /// Load the image of `actor_type`. With a digest, any other file is refused
    /// before its code runs. Take the digest from a trusted release record.
    pub fn load(path: impl AsRef<Path>, actor_type: &str, sha256: Option<&[u8; 32]>) -> Result<Self> {
        let path = path.as_ref();
        let c_path = std::ffi::CString::new(path.as_os_str().as_bytes())
            .map_err(|_| Error { status: status::INVALID_ARG, what: "NUL in path".into() })?;
        let digest = sha256.map_or(ptr::null(), |d| d.as_ptr());
        let mut image = ptr::null_mut();
        check(unsafe { ffi::atto_native_image_load(c_path.as_ptr(), digest, cstr(actor_type)?.as_ptr(), &mut image) },
              &format!("load {}", path.display()))?;
        Ok(NativeImage(image))
    }

    /// Take the real field names from a text the compiler wrote: a state
    /// manifest, or an `.attoabi`, which also says whether the actor replies.
    /// Refused if it does not describe this image exactly.
    pub fn describe(self, manifest: &str) -> Result<Self> {
        check(unsafe { ffi::atto_native_image_describe(self.0, manifest.as_ptr().cast(), manifest.len() as u32) },
              "manifest does not describe the image")?;
        Ok(self)
    }
}

/// How a compiled actor appears to others. It takes `i64` messages of type
/// `message` and answers with `i64`s of type `reply`. If the image was described
/// with its `.attoabi`, `None` means "Reply" when it replies. Otherwise use `None`
/// if it never sends: a call then fails with `NO_REPLY` instead of a made-up 0.
#[derive(Debug, Clone)]
pub struct NativeOptions<'a> {
    pub message: &'a str,
    pub reply: Option<&'a str>,
    pub max_heap: u64,
    pub mailbox: u32,
}

impl Default for NativeOptions<'_> {
    fn default() -> Self {
        NativeOptions { message: "Message", reply: None, max_heap: 64 << 10, mailbox: 0 }
    }
}

pub(crate) struct Host(*mut ffi::atto_native_host);
impl Drop for Host {
    fn drop(&mut self) {
        unsafe { ffi::atto_native_host_destroy(self.0) }
    }
}

impl Host {
    /// `None` if the turn belongs to a Rust actor.
    pub(crate) fn run_turn(&self, turn: u64) -> Option<Result<()>> {
        match unsafe { ffi::atto_native_run_turn(self.0, turn) } {
            status::NO_SUCH_ACTOR => None,
            st => Some(check(st, "native_run_turn")),
        }
    }
}

impl Runtime {
    /// Run a compiled actor in this runtime.
    pub fn spawn_native(&mut self, name: &str, image: &NativeImage, options: &NativeOptions) -> Result<ActorId> {
        if self.native.is_none() {
            let mut host = ptr::null_mut();
            check(unsafe { ffi::atto_native_host_create(self.raw(), &mut host) }, "native_host_create")?;
            self.native = Some(Host(host));
        }
        let host = self.native.as_ref().expect("created above").0;
        let message = cstr(options.message)?;
        let reply = options.reply.map(cstr).transpose()?;
        let o = ffi::atto_native_options {
            size: std::mem::size_of::<ffi::atto_native_options>() as u32,
            mailbox_capacity: options.mailbox,
            max_heap_bytes: options.max_heap,
            message_type: message.as_ptr(),
            reply_type: reply.as_ref().map_or(ptr::null(), |r| r.as_ptr()),
            field_names: ptr::null(),
        };
        let mut id = 0;
        check(unsafe { ffi::atto_native_spawn(host, image.0, cstr(name)?.as_ptr(), &o, &mut id) }, name)?;
        self.native_actors.insert(id);
        Ok(id)
    }

    /// Give a live compiled actor new code between two of its turns. State,
    /// mailbox and id stay. `STATE` if no rule can convert its state, or while an
    /// earlier migration still waits. A failed migration keeps the old state and code.
    pub fn publish(&mut self, actor: ActorId, image: &NativeImage) -> Result<()> {
        match &self.native {
            Some(host) if self.native_actors.contains(&actor) => {
                check(unsafe { ffi::atto_native_publish(host.0, actor, image.0) }, "publish")
            }
            _ => Err(Error { status: status::NO_SUCH_ACTOR, what: "publish: not a native actor".into() }),
        }
    }
}
