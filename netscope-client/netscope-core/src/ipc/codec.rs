use std::net::{IpAddr, Ipv4Addr, Ipv6Addr};

use crate::error::CodecError;
use crate::ipc::frame::{
    AckFrame, ClientHelloFrame, DaemonHelloFrame, ErrVersionFrame, FlowChangeType, FlowDeltaFrame,
    HeartbeatFrame, ProcessChangeType, ProcessEventFrame, ResyncReason, ShutdownReason, WireFrame,
    frame_type,
};
use crate::ipc::{FRAME_HEADER_SIZE, MAX_PAYLOAD_SIZE, MAX_STRING_LENGTH};
use crate::model::{CloseReason, Endpoint, FlowState, ProcessKey, Protocol, TrafficCounters};

/// Bounds-checked cursor borrowing a raw byte slice (`&'a [u8]`).
///
/// The lifetime `'a` guarantees `FrameReader` cannot outlive the buffer it parses.
pub struct FrameReader<'a> {
    buf: &'a [u8],
    pos: usize,
}

impl<'a> FrameReader<'a> {
    pub const fn new(buf: &'a [u8]) -> Self {
        Self { buf, pos: 0 }
    }

    pub const fn remaining(&self) -> usize {
        self.buf.len().saturating_sub(self.pos)
    }

    fn read_exact_slice(&mut self, len: usize) -> Result<&'a [u8], CodecError> {
        let available = self.remaining();
        if available < len {
            return Err(CodecError::UnexpectedEof {
                needed: len,
                available,
            });
        }
        let slice = &self.buf[self.pos..self.pos + len];
        self.pos += len;
        Ok(slice)
    }

    pub fn read_u8(&mut self) -> Result<u8, CodecError> {
        Ok(self.read_exact_slice(1)?[0])
    }

    pub fn read_u16(&mut self) -> Result<u16, CodecError> {
        let bytes: [u8; 2] = self
            .read_exact_slice(2)?
            .try_into()
            .expect("slice length checked to 2");
        Ok(u16::from_le_bytes(bytes))
    }

    pub fn read_u32(&mut self) -> Result<u32, CodecError> {
        let bytes: [u8; 4] = self
            .read_exact_slice(4)?
            .try_into()
            .expect("slice length checked to 4");
        Ok(u32::from_le_bytes(bytes))
    }

    pub fn read_u64(&mut self) -> Result<u64, CodecError> {
        let bytes: [u8; 8] = self
            .read_exact_slice(8)?
            .try_into()
            .expect("slice length checked to 8");
        Ok(u64::from_le_bytes(bytes))
    }

    /// Reads `[len: u16 LE][utf8_bytes]`. Uses lossy UTF-8 so unusual `/proc` names don't fail parsing.
    pub fn read_string(&mut self) -> Result<String, CodecError> {
        let len = usize::from(self.read_u16()?);
        let bytes = self.read_exact_slice(len)?;
        Ok(String::from_utf8_lossy(bytes).into_owned())
    }

    /// Reads `[family: u8][4 or 16 big-endian IP bytes]` matching `ByteReader::ReadIPAddress`.
    pub fn read_ip(&mut self) -> Result<IpAddr, CodecError> {
        let family = self.read_u8()?;
        match family {
            0 => {
                let octets: [u8; 4] = self
                    .read_exact_slice(4)?
                    .try_into()
                    .expect("slice length checked to 4");
                Ok(IpAddr::V4(Ipv4Addr::from(octets)))
            }
            1 => {
                let octets: [u8; 16] = self
                    .read_exact_slice(16)?
                    .try_into()
                    .expect("slice length checked to 16");
                Ok(IpAddr::V6(Ipv6Addr::from(octets)))
            }
            other => Err(CodecError::InvalidAddressFamily(other)),
        }
    }

    pub fn ensure_consumed(&self, frame_type_byte: u8) -> Result<(), CodecError> {
        let remaining = self.remaining();
        if remaining != 0 {
            return Err(CodecError::TrailingBytes {
                frame_type: frame_type_byte,
                remaining,
            });
        }
        Ok(())
    }
}

#[derive(Debug, Default)]
pub struct FrameWriter {
    buf: Vec<u8>,
}

impl FrameWriter {
    pub fn new() -> Self {
        Self { buf: Vec::new() }
    }

    pub fn write_u8(&mut self, val: u8) {
        self.buf.push(val);
    }

    pub fn write_u16(&mut self, val: u16) {
        self.buf.extend_from_slice(&val.to_le_bytes());
    }

    pub fn write_u32(&mut self, val: u32) {
        self.buf.extend_from_slice(&val.to_le_bytes());
    }

    pub fn write_u64(&mut self, val: u64) {
        self.buf.extend_from_slice(&val.to_le_bytes());
    }

    /// Writes `[len: u16 LE][bytes]`, clamping safely on a UTF-8 char boundary up to `MAX_STRING_LENGTH`.
    pub fn write_string(&mut self, s: &str) {
        let bytes = s.as_bytes();
        let mut len = bytes.len().min(MAX_STRING_LENGTH);
        while len > 0 && !s.is_char_boundary(len) {
            len -= 1;
        }
        let len_u16 = u16::try_from(len).expect("len clamped to MAX_STRING_LENGTH");
        self.write_u16(len_u16);
        self.buf.extend_from_slice(&bytes[..len]);
    }

    pub fn write_ip(&mut self, addr: IpAddr) {
        match addr {
            IpAddr::V4(v4) => {
                self.write_u8(0);
                self.buf.extend_from_slice(&v4.octets());
            }
            IpAddr::V6(v6) => {
                self.write_u8(1);
                self.buf.extend_from_slice(&v6.octets());
            }
        }
    }

    /// Prepends `[payload_length: u32 LE][frame_type: u8]` and returns the complete wire frame.
    pub fn into_framed(self, frame_type_byte: u8) -> Result<Vec<u8>, CodecError> {
        let payload_len = self.buf.len().saturating_add(1);
        if payload_len > MAX_PAYLOAD_SIZE {
            return Err(CodecError::PayloadTooLarge {
                size: payload_len,
                max: MAX_PAYLOAD_SIZE,
            });
        }
        let payload_len_u32 = u32::try_from(payload_len).expect("bounded by MAX_PAYLOAD_SIZE");

        let mut framed = Vec::with_capacity(FRAME_HEADER_SIZE + self.buf.len());
        framed.extend_from_slice(&payload_len_u32.to_le_bytes());
        framed.push(frame_type_byte);
        framed.extend_from_slice(&self.buf);
        Ok(framed)
    }
}

/// Validates a raw `payload_length` read from the 4-byte wire prefix and returns `body_len`.
pub fn validate_payload_length(payload_length: u32) -> Result<usize, CodecError> {
    let len = payload_length as usize;
    if !(1..=MAX_PAYLOAD_SIZE).contains(&len) {
        return Err(CodecError::InvalidPayloadLength {
            len: payload_length,
            max: MAX_PAYLOAD_SIZE,
        });
    }
    Ok(len - 1)
}

/// Encodes a `CLIENT_HELLO` frame (`protocol_version: u16, from_seq: u64`).
pub fn encode_client_hello(protocol_version: u16, from_seq: u64) -> Vec<u8> {
    let mut w = FrameWriter::new();
    w.write_u16(protocol_version);
    w.write_u64(from_seq);
    w.into_framed(frame_type::CLIENT_HELLO)
        .expect("CLIENT_HELLO is 11 bytes, always fits")
}

/// Encodes any `WireFrame` into complete framed bytes (useful for tests and round-trips).
pub fn encode_frame(frame: &WireFrame) -> Result<Vec<u8>, CodecError> {
    let mut w = FrameWriter::new();
    let ftype = match frame {
        WireFrame::DaemonHello(h) => {
            w.write_u64(h.instance_id);
            w.write_u16(h.protocol_version);
            w.write_u16(h.schema_version);
            w.write_u32(h.daemon_pid);
            w.write_u64(h.uptime_ms);
            w.write_u64(h.current_seq);
            w.write_u32(h.active_flow_count);
            frame_type::DAEMON_HELLO
        }
        WireFrame::ClientHello(h) => {
            w.write_u16(h.protocol_version);
            w.write_u64(h.from_seq);
            frame_type::CLIENT_HELLO
        }
        WireFrame::Ack(a) => {
            w.write_u64(a.replay_start_seq);
            w.write_u32(a.replay_count);
            frame_type::ACK
        }
        WireFrame::ErrVersion(e) => {
            w.write_u16(e.server_protocol_version);
            w.write_u16(e.server_schema_version);
            frame_type::ERR_VERSION
        }
        WireFrame::ErrSeqTooOld {
            oldest_available_seq,
        } => {
            w.write_u64(*oldest_available_seq);
            frame_type::ERR_SEQ_TOO_OLD
        }
        WireFrame::FlowDelta(d) => {
            w.write_u64(d.seq);
            w.write_u8(d.change_type as u8);
            w.write_u64(d.flow_id);
            w.write_u32(d.pid);
            w.write_u64(d.process_start_time);
            w.write_ip(d.source.addr);
            w.write_u16(d.source.port);
            w.write_ip(d.destination.addr);
            w.write_u16(d.destination.port);
            w.write_u8(d.protocol as u8);
            w.write_u64(d.stats.upload_bytes);
            w.write_u64(d.stats.download_bytes);
            w.write_u64(d.stats.upload_packets);
            w.write_u64(d.stats.download_packets);
            w.write_u64(d.first_seen_ms);
            w.write_u64(d.last_seen_ms);
            w.write_u8(d.state as u8);
            w.write_u8(d.close_reason as u8);
            w.write_string(&d.hostname);
            w.write_u32(d.ifindex);
            frame_type::FLOW_DELTA
        }
        WireFrame::ProcessEvent(p) => {
            w.write_u64(p.seq);
            w.write_u8(p.change_type as u8);
            w.write_u32(p.key.pid);
            w.write_u64(p.key.start_time);
            w.write_u64(p.end_time.unwrap_or(0));
            let (parent_pid, parent_start) = match p.parent {
                Some(parent) => (parent.pid, parent.start_time),
                None => (0, 0),
            };
            w.write_u32(parent_pid);
            w.write_u64(parent_start);
            w.write_string(&p.name);
            w.write_string(&p.exe_path);
            frame_type::PROCESS_EVENT
        }
        WireFrame::Heartbeat(hb) => {
            w.write_u64(hb.current_seq);
            w.write_u32(hb.active_flow_count);
            frame_type::HEARTBEAT
        }
        WireFrame::ResyncRequired(reason) => {
            w.write_u8((*reason).into());
            frame_type::RESYNC_REQUIRED
        }
        WireFrame::Shutdown(reason) => {
            w.write_u8((*reason).into());
            frame_type::SHUTDOWN_FRAME
        }
        WireFrame::Unknown {
            frame_type,
            payload,
        } => {
            w.buf.extend_from_slice(payload);
            *frame_type
        }
    };
    w.into_framed(ftype)
}

/// Decodes one complete framed message `[len: u32 LE][type: u8][body]` from a byte buffer.
/// Returns `(decoded_frame, bytes_consumed)`.
pub fn decode_framed_bytes(bytes: &[u8]) -> Result<(WireFrame, usize), CodecError> {
    if bytes.len() < FRAME_HEADER_SIZE {
        return Err(CodecError::UnexpectedEof {
            needed: FRAME_HEADER_SIZE,
            available: bytes.len(),
        });
    }

    let len_bytes: [u8; 4] = bytes[0..4].try_into().expect("4 header bytes checked");
    let payload_len = u32::from_le_bytes(len_bytes);
    let body_len = validate_payload_length(payload_len)?;
    let frame_type_byte = bytes[4];

    let total_len = FRAME_HEADER_SIZE + body_len;
    if bytes.len() < total_len {
        return Err(CodecError::UnexpectedEof {
            needed: total_len,
            available: bytes.len(),
        });
    }

    let body = &bytes[FRAME_HEADER_SIZE..FRAME_HEADER_SIZE + body_len];
    let frame = decode_frame_body(frame_type_byte, body)?;
    Ok((frame, total_len))
}

/// Decodes a frame given its `frame_type` byte and payload `body` (everything after the 5-byte header).
pub fn decode_frame_body(frame_type_byte: u8, body: &[u8]) -> Result<WireFrame, CodecError> {
    let mut r = FrameReader::new(body);

    let frame = match frame_type_byte {
        frame_type::DAEMON_HELLO => {
            let hello = DaemonHelloFrame {
                instance_id: r.read_u64()?,
                protocol_version: r.read_u16()?,
                schema_version: r.read_u16()?,
                daemon_pid: r.read_u32()?,
                uptime_ms: r.read_u64()?,
                current_seq: r.read_u64()?,
                active_flow_count: r.read_u32()?,
            };
            r.ensure_consumed(frame_type_byte)?;
            WireFrame::DaemonHello(hello)
        }
        frame_type::CLIENT_HELLO => {
            let hello = ClientHelloFrame {
                protocol_version: r.read_u16()?,
                from_seq: r.read_u64()?,
            };
            r.ensure_consumed(frame_type_byte)?;
            WireFrame::ClientHello(hello)
        }
        frame_type::ACK => {
            let ack = AckFrame {
                replay_start_seq: r.read_u64()?,
                replay_count: r.read_u32()?,
            };
            r.ensure_consumed(frame_type_byte)?;
            WireFrame::Ack(ack)
        }
        frame_type::ERR_VERSION => {
            let err = ErrVersionFrame {
                server_protocol_version: r.read_u16()?,
                server_schema_version: r.read_u16()?,
            };
            r.ensure_consumed(frame_type_byte)?;
            WireFrame::ErrVersion(err)
        }
        frame_type::ERR_SEQ_TOO_OLD => {
            let oldest_available_seq = r.read_u64()?;
            r.ensure_consumed(frame_type_byte)?;
            WireFrame::ErrSeqTooOld {
                oldest_available_seq,
            }
        }
        frame_type::FLOW_DELTA => {
            let seq = r.read_u64()?;
            let change_type = FlowChangeType::try_from(r.read_u8()?)?;
            let flow_id = r.read_u64()?;
            let pid = r.read_u32()?;
            let process_start_time = r.read_u64()?;
            let src_addr = r.read_ip()?;
            let src_port = r.read_u16()?;
            let dst_addr = r.read_ip()?;
            let dst_port = r.read_u16()?;
            let protocol = Protocol::from(r.read_u8()?);
            let stats = TrafficCounters {
                upload_bytes: r.read_u64()?,
                download_bytes: r.read_u64()?,
                upload_packets: r.read_u64()?,
                download_packets: r.read_u64()?,
            };
            let first_seen_ms = r.read_u64()?;
            let last_seen_ms = r.read_u64()?;
            let state_byte = r.read_u8()?;
            let state = FlowState::try_from(state_byte).map_err(CodecError::InvalidFlowState)?;
            let close_reason = CloseReason::from(r.read_u8()?);
            let hostname = r.read_string()?;
            let ifindex = r.read_u32()?;
            r.ensure_consumed(frame_type_byte)?;

            WireFrame::FlowDelta(FlowDeltaFrame {
                seq,
                change_type,
                flow_id,
                pid,
                process_start_time,
                source: Endpoint::new(src_addr, src_port),
                destination: Endpoint::new(dst_addr, dst_port),
                protocol,
                stats,
                first_seen_ms,
                last_seen_ms,
                state,
                close_reason,
                hostname,
                ifindex,
            })
        }
        frame_type::PROCESS_EVENT => {
            let seq = r.read_u64()?;
            let change_type = ProcessChangeType::try_from(r.read_u8()?)?;
            let pid = r.read_u32()?;
            let start_time = r.read_u64()?;
            let raw_end_time = r.read_u64()?;
            let parent_pid = r.read_u32()?;
            let parent_start_time = r.read_u64()?;
            let name = r.read_string()?;
            let exe_path = r.read_string()?;
            r.ensure_consumed(frame_type_byte)?;

            WireFrame::ProcessEvent(ProcessEventFrame {
                seq,
                change_type,
                key: ProcessKey::new(pid, start_time),
                end_time: (raw_end_time != 0).then_some(raw_end_time),
                parent: ProcessKey::from_optional_parent(parent_pid, parent_start_time),
                name,
                exe_path,
            })
        }
        frame_type::HEARTBEAT => {
            let hb = HeartbeatFrame {
                current_seq: r.read_u64()?,
                active_flow_count: r.read_u32()?,
            };
            r.ensure_consumed(frame_type_byte)?;
            WireFrame::Heartbeat(hb)
        }
        frame_type::RESYNC_REQUIRED => {
            let reason = ResyncReason::from(r.read_u8()?);
            r.ensure_consumed(frame_type_byte)?;
            WireFrame::ResyncRequired(reason)
        }
        frame_type::SHUTDOWN_FRAME => {
            let reason = ShutdownReason::from(r.read_u8()?);
            r.ensure_consumed(frame_type_byte)?;
            WireFrame::Shutdown(reason)
        }
        other => WireFrame::Unknown {
            frame_type: other,
            payload: body.to_vec(),
        },
    };

    Ok(frame)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::ipc::{IPC_SCHEMA_VERSION, PROTOCOL_VERSION};

    #[test]
    fn golden_client_hello_matches_cpp_byte_writer() {
        // Equivalent to C++:
        // ByteWriter w; w.WriteU16(1); w.WriteU64(42); w.PrependFrameHeader(0x02);
        // payload_length = 1 (type) + 2 (proto) + 8 (from_seq) = 11
        let encoded = encode_client_hello(PROTOCOL_VERSION, 42);
        let expected: Vec<u8> = vec![
            11, 0, 0, 0,    // payload_length = 11 LE
            0x02, // CLIENT_HELLO
            1, 0, // protocol_version = 1 LE
            42, 0, 0, 0, 0, 0, 0, 0, // from_seq = 42 LE
        ];
        assert_eq!(encoded, expected);

        let (decoded, consumed) = decode_framed_bytes(&encoded).unwrap();
        assert_eq!(consumed, encoded.len());
        assert_eq!(
            decoded,
            WireFrame::ClientHello(ClientHelloFrame {
                protocol_version: 1,
                from_seq: 42,
            })
        );
    }

    #[test]
    fn golden_daemon_hello_bytes_decode() {
        let mut raw = Vec::new();
        raw.extend_from_slice(&37u32.to_le_bytes()); // payload_length = 1 + 36 = 37
        raw.push(0x01); // DAEMON_HELLO
        raw.extend_from_slice(&0x1122_3344_5566_7788u64.to_le_bytes());
        raw.extend_from_slice(&PROTOCOL_VERSION.to_le_bytes());
        raw.extend_from_slice(&IPC_SCHEMA_VERSION.to_le_bytes());
        raw.extend_from_slice(&4120u32.to_le_bytes());
        raw.extend_from_slice(&94_000u64.to_le_bytes());
        raw.extend_from_slice(&500u64.to_le_bytes());
        raw.extend_from_slice(&12u32.to_le_bytes());

        let (frame, consumed) = decode_framed_bytes(&raw).unwrap();
        assert_eq!(consumed, raw.len());
        assert_eq!(
            frame,
            WireFrame::DaemonHello(DaemonHelloFrame {
                instance_id: 0x1122_3344_5566_7788,
                protocol_version: 1,
                schema_version: 3,
                daemon_pid: 4120,
                uptime_ms: 94_000,
                current_seq: 500,
                active_flow_count: 12,
            })
        );
    }

    #[test]
    fn round_trip_flow_delta_ipv4_and_ipv6() {
        let frames = vec![
            WireFrame::FlowDelta(FlowDeltaFrame {
                seq: 10,
                change_type: FlowChangeType::Created,
                flow_id: 7,
                pid: 54300,
                process_start_time: 1_700_000_000_000,
                source: Endpoint::new(IpAddr::V4(Ipv4Addr::new(10, 0, 2, 15)), 51420),
                destination: Endpoint::new(IpAddr::V4(Ipv4Addr::new(142, 251, 155, 4)), 443),
                protocol: Protocol::Tcp,
                stats: TrafficCounters {
                    upload_bytes: 1024,
                    download_bytes: 4096,
                    upload_packets: 8,
                    download_packets: 12,
                },
                first_seen_ms: 1_700_000_001_000,
                last_seen_ms: 1_700_000_002_000,
                state: FlowState::Active,
                close_reason: CloseReason::NotClosed,
                hostname: String::from("i.ytimg.com"),
                ifindex: 2,
            }),
            WireFrame::FlowDelta(FlowDeltaFrame {
                seq: 11,
                change_type: FlowChangeType::Closed,
                flow_id: 7,
                pid: 54300,
                process_start_time: 0, // C++ sends 0 on UPDATED and CLOSED
                source: Endpoint::new(IpAddr::V6(Ipv6Addr::LOCALHOST), 8080),
                destination: Endpoint::new(
                    IpAddr::V6("2606:4700:4700::1111".parse().unwrap()),
                    443,
                ),
                protocol: Protocol::Udp,
                stats: TrafficCounters {
                    upload_bytes: 2048,
                    download_bytes: 8192,
                    upload_packets: 16,
                    download_packets: 24,
                },
                first_seen_ms: 1_700_000_001_000,
                last_seen_ms: 1_700_000_005_000,
                state: FlowState::Closed,
                close_reason: CloseReason::IdleTimeout,
                hostname: String::new(),
                ifindex: 3,
            }),
        ];

        for frame in frames {
            let bytes = encode_frame(&frame).unwrap();
            let (decoded, consumed) = decode_framed_bytes(&bytes).unwrap();
            assert_eq!(consumed, bytes.len());
            assert_eq!(decoded, frame);
        }
    }

    #[test]
    fn round_trip_process_event_and_control_frames() {
        let frames = vec![
            WireFrame::ProcessEvent(ProcessEventFrame {
                seq: 1,
                change_type: ProcessChangeType::Created,
                key: ProcessKey::new(1245, 2000),
                end_time: None,
                parent: Some(ProcessKey::new(1200, 1000)),
                name: String::from("Isolated Web Co"),
                exe_path: String::from("/usr/lib/firefox/firefox"),
            }),
            WireFrame::ProcessEvent(ProcessEventFrame {
                seq: 2,
                change_type: ProcessChangeType::Closed,
                key: ProcessKey::new(1245, 2000),
                end_time: Some(9000),
                parent: None,
                name: String::from("Isolated Web Co"),
                exe_path: String::from("/usr/lib/firefox/firefox"),
            }),
            WireFrame::Ack(AckFrame {
                replay_start_seq: 1,
                replay_count: 5,
            }),
            WireFrame::ErrVersion(ErrVersionFrame {
                server_protocol_version: 1,
                server_schema_version: 3,
            }),
            WireFrame::ErrSeqTooOld {
                oldest_available_seq: 55,
            },
            WireFrame::Heartbeat(HeartbeatFrame {
                current_seq: 99,
                active_flow_count: 4,
            }),
            WireFrame::ResyncRequired(ResyncReason::QueueOverflow),
            WireFrame::Shutdown(ShutdownReason::Normal),
            WireFrame::Unknown {
                frame_type: 0x7F,
                payload: vec![1, 2, 3, 4],
            },
        ];

        for frame in frames {
            let bytes = encode_frame(&frame).unwrap();
            let (decoded, consumed) = decode_framed_bytes(&bytes).unwrap();
            assert_eq!(consumed, bytes.len());
            assert_eq!(decoded, frame);
        }
    }

    #[test]
    fn reject_invalid_lengths_truncation_and_trailing_bytes() {
        // Zero payload length violates `payload_length >= 1`
        let bad_len = [0u8, 0, 0, 0, 0x20];
        assert_eq!(
            decode_framed_bytes(&bad_len),
            Err(CodecError::InvalidPayloadLength {
                len: 0,
                max: MAX_PAYLOAD_SIZE,
            })
        );

        // Exceeds MAX_PAYLOAD_SIZE
        let too_big = (MAX_PAYLOAD_SIZE as u32 + 1).to_le_bytes();
        let frame_too_big = [too_big[0], too_big[1], too_big[2], too_big[3], 0x20];
        assert_eq!(
            decode_framed_bytes(&frame_too_big),
            Err(CodecError::InvalidPayloadLength {
                len: MAX_PAYLOAD_SIZE as u32 + 1,
                max: MAX_PAYLOAD_SIZE,
            })
        );

        // Truncated body
        let truncated = [12u8, 0, 0, 0, frame_type::HEARTBEAT, 1, 2];
        assert!(matches!(
            decode_framed_bytes(&truncated),
            Err(CodecError::UnexpectedEof { .. })
        ));

        // Trailing extra byte in HEARTBEAT (expects 12 body bytes, sent 13)
        let mut extra = vec![14u8, 0, 0, 0, frame_type::HEARTBEAT];
        extra.extend_from_slice(&[0u8; 13]);
        assert_eq!(
            decode_framed_bytes(&extra),
            Err(CodecError::TrailingBytes {
                frame_type: frame_type::HEARTBEAT,
                remaining: 1
            })
        );
    }

    #[test]
    fn write_string_truncates_safely_on_utf8_boundary() {
        let mut w = FrameWriter::new();
        // 255 'a' bytes + 4-byte emoji = 259 bytes; clamping at 256 must drop the partial emoji -> 255
        let mut s = "a".repeat(255);
        s.push('🚀');
        w.write_string(&s);

        let framed = w.into_framed(0x7F).unwrap();
        let (decoded, _) = decode_framed_bytes(&framed).unwrap();
        if let WireFrame::Unknown { payload, .. } = decoded {
            let mut r = FrameReader::new(&payload);
            let parsed = r.read_string().unwrap();
            assert_eq!(parsed.len(), 255);
            assert!(parsed.chars().all(|c| c == 'a'));
        } else {
            panic!("expected Unknown frame");
        }
    }
}
