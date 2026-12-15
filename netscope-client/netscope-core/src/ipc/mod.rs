pub mod client;
pub mod codec;
pub mod frame;

/// IPC protocol constants matching `netscope::ipc` in `WireProtocol.h`.
pub const PROTOCOL_VERSION: u16 = 1;
pub const IPC_SCHEMA_VERSION: u16 = 3;
pub const MAX_PAYLOAD_SIZE: usize = 65_536;
pub const FRAME_HEADER_SIZE: usize = 5;
pub const MAX_STRING_LENGTH: usize = 256;

pub use client::{IpcClient, IpcClientConfig};
pub use codec::{
    FrameReader, FrameWriter, decode_frame_body, decode_framed_bytes, encode_client_hello,
    encode_frame, validate_payload_length,
};
pub use frame::*;
