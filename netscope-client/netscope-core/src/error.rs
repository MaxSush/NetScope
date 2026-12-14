use thiserror::Error;

#[derive(Debug, Error, PartialEq)]
pub enum CodecError {
    #[error("unexpected end of frame: needed {needed} bytes, only {available} available")]
    UnexpectedEof { needed: usize, available: usize },

    #[error("invalid frame payload length {len} (expected 1..={max})")]
    InvalidPayloadLength { len: u32, max: usize },

    #[error("frame payload exceeds max size ({size} > {max})")]
    PayloadTooLarge { size: usize, max: usize },

    #[error("frame 0x{frame_type:02x} had {remaining} trailing unread bytes")]
    TrailingBytes { frame_type: u8, remaining: usize },

    #[error("invalid IP address family byte: {0}")]
    InvalidAddressFamily(u8),

    #[error("invalid FLOW_DELTA change_type: {0}")]
    InvalidFlowChangeType(u8),

    #[error("invalid PROCESS_EVENT change_type: {0}")]
    InvalidProcessChangeType(u8),

    #[error("invalid FlowState byte: {0}")]
    InvalidFlowState(u8),
}
