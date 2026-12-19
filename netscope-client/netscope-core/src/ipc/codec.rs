use std::net::{IpAddr, Ipv4Addr, Ipv6Addr};

use crate::error::CodecError;
use crate::ipc::frame::{
    AckFrame, ClientHelloFrame, DaemonHelloFrame, ErrVersionFrame, FlowChangeType, FlowDeltaFrame,
    HeartbeatFrame, HistoryReqFrame, HistoryRespChunk, ProcessChangeType, ProcessEventFrame,
    ResyncReason, RpcErrorCode, RpcErrorFrame, ShutdownReason, SnapshotReqFrame, SnapshotRespChunk,
    WireFrame, frame_type,
};
use crate::ipc::{FRAME_HEADER_SIZE, MAX_PAYLOAD_SIZE, MAX_STRING_LENGTH};
use crate::model::{
    CanonicalFlowKey, CloseReason, Endpoint, FlowRecord, FlowState, HistoryQuery,
    InterfaceBandwidthRollup, ProcessBandwidthRollup, ProcessInfo, ProcessKey, Protocol,
    TrafficCounters,
};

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

    pub fn read_i64(&mut self) -> Result<i64, CodecError> {
        let bytes: [u8; 8] = self
            .read_exact_slice(8)?
            .try_into()
            .expect("slice length checked to 8");
        Ok(i64::from_le_bytes(bytes))
    }

    pub fn read_bool_u8(&mut self) -> Result<bool, CodecError> {
        match self.read_u8()? {
            0 => Ok(false),
            1 => Ok(true),
            other => Err(CodecError::InvalidBoolByte(other)),
        }
    }

    pub fn read_optional_uid(&mut self) -> Result<Option<u32>, CodecError> {
        let known = self.read_bool_u8()?;
        let uid = self.read_u32()?;
        Ok(known.then_some(uid))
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

    pub fn write_i64(&mut self, val: i64) {
        self.buf.extend_from_slice(&val.to_le_bytes());
    }

    pub fn write_bool_u8(&mut self, val: bool) {
        self.write_u8(if val { 1 } else { 0 });
    }

    pub fn write_optional_uid(&mut self, uid: Option<u32>) {
        self.write_bool_u8(uid.is_some());
        self.write_u32(uid.unwrap_or(0));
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

/// Encodes a `SNAPSHOT_REQ` frame (`request_id: u64, flags: u32`).
pub fn encode_snapshot_req(request_id: u64, flags: u32) -> Vec<u8> {
    let mut w = FrameWriter::new();
    w.write_u64(request_id);
    w.write_u32(flags);
    w.into_framed(frame_type::SNAPSHOT_REQ)
        .expect("SNAPSHOT_REQ is 13 bytes, always fits")
}

/// Encodes a `HISTORY_REQ` frame.
pub fn encode_history_req(request_id: u64, query: &HistoryQuery) -> Vec<u8> {
    let mut w = FrameWriter::new();
    w.write_u64(request_id);
    w.write_u32(query.closed_flows_limit);
    w.write_i64(query.process_hourly_since_ms);
    w.write_u32(query.process_hourly_limit);
    w.write_i64(query.process_daily_since_ms);
    w.write_u32(query.process_daily_limit);
    w.write_i64(query.interface_hourly_since_ms);
    w.write_u32(query.interface_hourly_limit);
    w.write_i64(query.interface_daily_since_ms);
    w.write_u32(query.interface_daily_limit);
    w.into_framed(frame_type::HISTORY_REQ)
        .expect("HISTORY_REQ is 61 bytes, always fits")
}

fn write_persisted_flow(w: &mut FrameWriter, f: &FlowRecord) {
    w.write_u64(f.db_flow_id.unwrap_or(0) as u64);
    w.write_u32(f.key.process.pid);
    w.write_u64(f.key.process.start_time);
    w.write_optional_uid(f.uid);
    w.write_u8(f.key.protocol as u8);
    w.write_string(f.interface_name.as_deref().unwrap_or(""));
    w.write_ip(f.key.local.addr);
    w.write_u16(f.key.local.port);
    w.write_ip(f.key.remote.addr);
    w.write_u16(f.key.remote.port);
    w.write_string(f.hostname.as_deref().unwrap_or(""));
    w.write_u64(f.stats.upload_bytes);
    w.write_u64(f.stats.download_bytes);
    w.write_u64(f.stats.upload_packets);
    w.write_u64(f.stats.download_packets);
    w.write_u64(f.first_seen_ms);
    w.write_u64(f.last_seen_ms);
    w.write_u8(f.state as u8);
    w.write_u8(f.close_reason as u8);
}

fn read_persisted_flow(r: &mut FrameReader<'_>) -> Result<FlowRecord, CodecError> {
    let db_flow_id = r.read_u64()?;
    let pid = r.read_u32()?;
    let process_start_time = r.read_u64()?;
    let uid = r.read_optional_uid()?;
    let protocol = Protocol::from(r.read_u8()?);
    let iface = r.read_string()?;
    let local_ip = r.read_ip()?;
    let local_port = r.read_u16()?;
    let remote_ip = r.read_ip()?;
    let remote_port = r.read_u16()?;
    let hostname = r.read_string()?;
    let upload_bytes = r.read_u64()?;
    let download_bytes = r.read_u64()?;
    let upload_packets = r.read_u64()?;
    let download_packets = r.read_u64()?;
    let first_seen_ms = r.read_u64()?;
    let last_seen_ms = r.read_u64()?;
    let state = FlowState::try_from(r.read_u8()?).map_err(CodecError::InvalidFlowState)?;
    let close_reason = CloseReason::from(r.read_u8()?);

    Ok(FlowRecord {
        key: CanonicalFlowKey {
            process: ProcessKey::new(pid, process_start_time),
            protocol,
            local: Endpoint::new(local_ip, local_port),
            remote: Endpoint::new(remote_ip, remote_port),
        },
        uid,
        db_flow_id: Some(db_flow_id as i64),
        ipc_flow_id: None,
        hostname: (!hostname.is_empty()).then_some(hostname),
        ifindex: 0,
        interface_name: (!iface.is_empty()).then_some(iface),
        stats: TrafficCounters {
            upload_bytes,
            download_bytes,
            upload_packets,
            download_packets,
        },
        first_seen_ms,
        last_seen_ms,
        state,
        close_reason,
    })
}

fn write_process_rollup(w: &mut FrameWriter, r: &ProcessBandwidthRollup) {
    w.write_i64(r.db_process_id);
    match r.process_key {
        Some(k) => {
            w.write_bool_u8(true);
            w.write_u32(k.pid);
            w.write_u64(k.start_time);
        }
        None => {
            w.write_bool_u8(false);
            w.write_u32(0);
            w.write_u64(0);
        }
    }
    w.write_optional_uid(r.uid);
    w.write_string(r.process_name.as_deref().unwrap_or(""));
    w.write_i64(r.bucket_timestamp_ms);
    w.write_u64(r.upload_bytes);
    w.write_u64(r.download_bytes);
    w.write_u64(r.flow_count);
}

fn read_process_rollup(r: &mut FrameReader<'_>) -> Result<ProcessBandwidthRollup, CodecError> {
    let db_process_id = r.read_i64()?;
    let has_key = r.read_bool_u8()?;
    let pid = r.read_u32()?;
    let start_time = r.read_u64()?;
    let uid = r.read_optional_uid()?;
    let proc_name = r.read_string()?;
    let bucket_timestamp_ms = r.read_i64()?;
    let upload_bytes = r.read_u64()?;
    let download_bytes = r.read_u64()?;
    let flow_count = r.read_u64()?;
    Ok(ProcessBandwidthRollup {
        db_process_id,
        process_key: has_key.then_some(ProcessKey::new(pid, start_time)),
        uid,
        process_name: (!proc_name.is_empty()).then_some(proc_name),
        bucket_timestamp_ms,
        upload_bytes,
        download_bytes,
        flow_count,
    })
}

fn write_interface_rollup(w: &mut FrameWriter, r: &InterfaceBandwidthRollup) {
    w.write_string(&r.interface_name);
    w.write_i64(r.bucket_timestamp_ms);
    w.write_u64(r.tx_bytes);
    w.write_u64(r.rx_bytes);
    w.write_u64(r.tx_packets);
    w.write_u64(r.rx_packets);
}

fn read_interface_rollup(r: &mut FrameReader<'_>) -> Result<InterfaceBandwidthRollup, CodecError> {
    Ok(InterfaceBandwidthRollup {
        interface_name: r.read_string()?,
        bucket_timestamp_ms: r.read_i64()?,
        tx_bytes: r.read_u64()?,
        rx_bytes: r.read_u64()?,
        tx_packets: r.read_u64()?,
        rx_packets: r.read_u64()?,
    })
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
            w.write_bool_u8(h.is_admin);
            w.write_u32(h.client_uid);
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
            w.write_u64(a.replay_end_seq);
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
            w.write_optional_uid(d.uid);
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
            w.write_optional_uid(p.uid);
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
        WireFrame::SnapshotReq(req) => {
            w.write_u64(req.request_id);
            w.write_u32(req.flags);
            frame_type::SNAPSHOT_REQ
        }
        WireFrame::SnapshotResp(chunk) => {
            w.write_u64(chunk.request_id);
            w.write_u32(chunk.chunk_index);
            w.write_bool_u8(chunk.is_last);
            w.write_u64(chunk.instance_id);
            w.write_u64(chunk.committed_watermark);
            w.write_u32(chunk.daemon_pid);
            w.write_u64(chunk.started_at_ms);
            w.write_bool_u8(chunk.is_admin);
            w.write_u32(chunk.client_uid);
            let proc_len =
                u16::try_from(chunk.processes.len()).map_err(|_| CodecError::PayloadTooLarge {
                    size: chunk.processes.len(),
                    max: u16::MAX as usize,
                })?;
            w.write_u16(proc_len);
            for p in &chunk.processes {
                w.write_u32(p.key.pid);
                w.write_u64(p.key.start_time);
                w.write_u64(p.end_time.unwrap_or(0));
                let (ppid, pstart) = match p.parent {
                    Some(par) => (par.pid, par.start_time),
                    None => (0, 0),
                };
                w.write_u32(ppid);
                w.write_u64(pstart);
                w.write_optional_uid(p.uid);
                w.write_string(&p.name);
                w.write_string(&p.exe_path);
            }
            let flow_len = u16::try_from(chunk.active_flows.len()).map_err(|_| {
                CodecError::PayloadTooLarge {
                    size: chunk.active_flows.len(),
                    max: u16::MAX as usize,
                }
            })?;
            w.write_u16(flow_len);
            for f in &chunk.active_flows {
                write_persisted_flow(&mut w, f);
            }
            frame_type::SNAPSHOT_RESP
        }
        WireFrame::HistoryReq(req) => {
            w.write_u64(req.request_id);
            w.write_u32(req.query.closed_flows_limit);
            w.write_i64(req.query.process_hourly_since_ms);
            w.write_u32(req.query.process_hourly_limit);
            w.write_i64(req.query.process_daily_since_ms);
            w.write_u32(req.query.process_daily_limit);
            w.write_i64(req.query.interface_hourly_since_ms);
            w.write_u32(req.query.interface_hourly_limit);
            w.write_i64(req.query.interface_daily_since_ms);
            w.write_u32(req.query.interface_daily_limit);
            frame_type::HISTORY_REQ
        }
        WireFrame::HistoryResp(chunk) => {
            w.write_u64(chunk.request_id);
            w.write_u32(chunk.chunk_index);
            w.write_bool_u8(chunk.is_last);
            w.write_bool_u8(chunk.is_admin);
            w.write_bool_u8(chunk.interface_rollups_restricted);

            let cf_len = u16::try_from(chunk.closed_flows.len()).map_err(|_| {
                CodecError::PayloadTooLarge {
                    size: chunk.closed_flows.len(),
                    max: u16::MAX as usize,
                }
            })?;
            w.write_u16(cf_len);
            for f in &chunk.closed_flows {
                write_persisted_flow(&mut w, f);
            }

            let ph_len = u16::try_from(chunk.process_hourly.len()).map_err(|_| {
                CodecError::PayloadTooLarge {
                    size: chunk.process_hourly.len(),
                    max: u16::MAX as usize,
                }
            })?;
            w.write_u16(ph_len);
            for r in &chunk.process_hourly {
                write_process_rollup(&mut w, r);
            }

            let pd_len = u16::try_from(chunk.process_daily.len()).map_err(|_| {
                CodecError::PayloadTooLarge {
                    size: chunk.process_daily.len(),
                    max: u16::MAX as usize,
                }
            })?;
            w.write_u16(pd_len);
            for r in &chunk.process_daily {
                write_process_rollup(&mut w, r);
            }

            let ih_len = u16::try_from(chunk.interface_hourly.len()).map_err(|_| {
                CodecError::PayloadTooLarge {
                    size: chunk.interface_hourly.len(),
                    max: u16::MAX as usize,
                }
            })?;
            w.write_u16(ih_len);
            for r in &chunk.interface_hourly {
                write_interface_rollup(&mut w, r);
            }

            let id_len = u16::try_from(chunk.interface_daily.len()).map_err(|_| {
                CodecError::PayloadTooLarge {
                    size: chunk.interface_daily.len(),
                    max: u16::MAX as usize,
                }
            })?;
            w.write_u16(id_len);
            for r in &chunk.interface_daily {
                write_interface_rollup(&mut w, r);
            }

            frame_type::HISTORY_RESP
        }
        WireFrame::RpcError(err) => {
            w.write_u64(err.request_id);
            w.write_u8(err.code.into());
            w.write_string(&err.message);
            frame_type::RPC_ERROR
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
                is_admin: r.read_bool_u8()?,
                client_uid: r.read_u32()?,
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
                replay_end_seq: r.read_u64()?,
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
            let uid = r.read_optional_uid()?;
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
                uid,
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
            let uid = r.read_optional_uid()?;
            let name = r.read_string()?;
            let exe_path = r.read_string()?;
            r.ensure_consumed(frame_type_byte)?;

            WireFrame::ProcessEvent(ProcessEventFrame {
                seq,
                change_type,
                key: ProcessKey::new(pid, start_time),
                end_time: (raw_end_time != 0).then_some(raw_end_time),
                parent: ProcessKey::from_optional_parent(parent_pid, parent_start_time),
                uid,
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
        frame_type::SNAPSHOT_REQ => {
            let req = SnapshotReqFrame {
                request_id: r.read_u64()?,
                flags: r.read_u32()?,
            };
            r.ensure_consumed(frame_type_byte)?;
            WireFrame::SnapshotReq(req)
        }
        frame_type::SNAPSHOT_RESP => {
            let request_id = r.read_u64()?;
            let chunk_index = r.read_u32()?;
            let is_last = r.read_bool_u8()?;
            let instance_id = r.read_u64()?;
            let committed_watermark = r.read_u64()?;
            let daemon_pid = r.read_u32()?;
            let started_at_ms = r.read_u64()?;
            let is_admin = r.read_bool_u8()?;
            let client_uid = r.read_u32()?;
            let proc_count = usize::from(r.read_u16()?);
            let mut processes = Vec::with_capacity(proc_count);
            for _ in 0..proc_count {
                let pid = r.read_u32()?;
                let start_time = r.read_u64()?;
                let raw_end = r.read_u64()?;
                let ppid = r.read_u32()?;
                let pstart = r.read_u64()?;
                let uid = r.read_optional_uid()?;
                let name = r.read_string()?;
                let exe_path = r.read_string()?;
                processes.push(ProcessInfo {
                    key: ProcessKey::new(pid, start_time),
                    parent: ProcessKey::from_optional_parent(ppid, pstart),
                    name,
                    exe_path,
                    end_time: (raw_end != 0).then_some(raw_end),
                    uid,
                });
            }
            let flow_count = usize::from(r.read_u16()?);
            let mut active_flows = Vec::with_capacity(flow_count);
            for _ in 0..flow_count {
                active_flows.push(read_persisted_flow(&mut r)?);
            }
            r.ensure_consumed(frame_type_byte)?;
            WireFrame::SnapshotResp(SnapshotRespChunk {
                request_id,
                chunk_index,
                is_last,
                instance_id,
                committed_watermark,
                daemon_pid,
                started_at_ms,
                is_admin,
                client_uid,
                processes,
                active_flows,
            })
        }
        frame_type::HISTORY_REQ => {
            let request_id = r.read_u64()?;
            let query = HistoryQuery {
                closed_flows_limit: r.read_u32()?,
                process_hourly_since_ms: r.read_i64()?,
                process_hourly_limit: r.read_u32()?,
                process_daily_since_ms: r.read_i64()?,
                process_daily_limit: r.read_u32()?,
                interface_hourly_since_ms: r.read_i64()?,
                interface_hourly_limit: r.read_u32()?,
                interface_daily_since_ms: r.read_i64()?,
                interface_daily_limit: r.read_u32()?,
            };
            r.ensure_consumed(frame_type_byte)?;
            WireFrame::HistoryReq(HistoryReqFrame { request_id, query })
        }
        frame_type::HISTORY_RESP => {
            let request_id = r.read_u64()?;
            let chunk_index = r.read_u32()?;
            let is_last = r.read_bool_u8()?;
            let is_admin = r.read_bool_u8()?;
            let interface_rollups_restricted = r.read_bool_u8()?;

            let cf_count = usize::from(r.read_u16()?);
            let mut closed_flows = Vec::with_capacity(cf_count);
            for _ in 0..cf_count {
                closed_flows.push(read_persisted_flow(&mut r)?);
            }

            let ph_count = usize::from(r.read_u16()?);
            let mut process_hourly = Vec::with_capacity(ph_count);
            for _ in 0..ph_count {
                process_hourly.push(read_process_rollup(&mut r)?);
            }

            let pd_count = usize::from(r.read_u16()?);
            let mut process_daily = Vec::with_capacity(pd_count);
            for _ in 0..pd_count {
                process_daily.push(read_process_rollup(&mut r)?);
            }

            let ih_count = usize::from(r.read_u16()?);
            let mut interface_hourly = Vec::with_capacity(ih_count);
            for _ in 0..ih_count {
                interface_hourly.push(read_interface_rollup(&mut r)?);
            }

            let id_count = usize::from(r.read_u16()?);
            let mut interface_daily = Vec::with_capacity(id_count);
            for _ in 0..id_count {
                interface_daily.push(read_interface_rollup(&mut r)?);
            }

            r.ensure_consumed(frame_type_byte)?;
            WireFrame::HistoryResp(HistoryRespChunk {
                request_id,
                chunk_index,
                is_last,
                is_admin,
                interface_rollups_restricted,
                closed_flows,
                process_hourly,
                process_daily,
                interface_hourly,
                interface_daily,
            })
        }
        frame_type::RPC_ERROR => {
            let request_id = r.read_u64()?;
            let code = RpcErrorCode::from(r.read_u8()?);
            let message = r.read_string()?;
            r.ensure_consumed(frame_type_byte)?;
            WireFrame::RpcError(RpcErrorFrame {
                request_id,
                code,
                message,
            })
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
        raw.extend_from_slice(&42u32.to_le_bytes()); // payload_length = 1 + 41 = 42
        raw.push(0x01); // DAEMON_HELLO
        raw.extend_from_slice(&0x1122_3344_5566_7788u64.to_le_bytes());
        raw.extend_from_slice(&PROTOCOL_VERSION.to_le_bytes());
        raw.extend_from_slice(&IPC_SCHEMA_VERSION.to_le_bytes());
        raw.extend_from_slice(&4120u32.to_le_bytes());
        raw.extend_from_slice(&94_000u64.to_le_bytes());
        raw.extend_from_slice(&500u64.to_le_bytes());
        raw.extend_from_slice(&12u32.to_le_bytes());
        raw.push(0); // is_admin = false
        raw.extend_from_slice(&1000u32.to_le_bytes());

        let (frame, consumed) = decode_framed_bytes(&raw).unwrap();
        assert_eq!(consumed, raw.len());
        assert_eq!(
            frame,
            WireFrame::DaemonHello(DaemonHelloFrame {
                instance_id: 0x1122_3344_5566_7788,
                protocol_version: 1,
                schema_version: 4,
                daemon_pid: 4120,
                uptime_ms: 94_000,
                current_seq: 500,
                active_flow_count: 12,
                is_admin: false,
                client_uid: 1000,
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
                uid: Some(1000),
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
                process_start_time: 1_700_000_000_000,
                uid: None,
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
    fn round_trip_process_event_rpc_and_control_frames() {
        let sample_flow = FlowRecord {
            key: CanonicalFlowKey {
                process: ProcessKey::new(1245, 2000),
                protocol: Protocol::Tcp,
                local: Endpoint::new(IpAddr::V4(Ipv4Addr::new(10, 0, 2, 15)), 50000),
                remote: Endpoint::new(IpAddr::V4(Ipv4Addr::new(1, 1, 1, 1)), 443),
            },
            uid: Some(1000),
            db_flow_id: Some(77),
            ipc_flow_id: None,
            hostname: Some(String::from("one.one.one.one")),
            ifindex: 0,
            interface_name: Some(String::from("eth0")),
            stats: TrafficCounters {
                upload_bytes: 100,
                download_bytes: 200,
                upload_packets: 2,
                download_packets: 4,
            },
            first_seen_ms: 1000,
            last_seen_ms: 2000,
            state: FlowState::Active,
            close_reason: CloseReason::NotClosed,
        };
        let frames = vec![
            WireFrame::ProcessEvent(ProcessEventFrame {
                seq: 1,
                change_type: ProcessChangeType::Created,
                key: ProcessKey::new(1245, 2000),
                end_time: None,
                parent: Some(ProcessKey::new(1200, 1000)),
                uid: Some(1000),
                name: String::from("Isolated Web Co"),
                exe_path: String::from("/usr/lib/firefox/firefox"),
            }),
            WireFrame::ProcessEvent(ProcessEventFrame {
                seq: 2,
                change_type: ProcessChangeType::Closed,
                key: ProcessKey::new(1245, 2000),
                end_time: Some(9000),
                parent: None,
                uid: None,
                name: String::from("Isolated Web Co"),
                exe_path: String::from("/usr/lib/firefox/firefox"),
            }),
            WireFrame::Ack(AckFrame {
                replay_start_seq: 1,
                replay_count: 5,
                replay_end_seq: 8,
            }),
            WireFrame::ErrVersion(ErrVersionFrame {
                server_protocol_version: 1,
                server_schema_version: 4,
            }),
            WireFrame::ErrSeqTooOld {
                oldest_available_seq: 55,
            },
            WireFrame::Heartbeat(HeartbeatFrame {
                current_seq: 99,
                active_flow_count: 4,
            }),
            WireFrame::ResyncRequired(ResyncReason::QueueOverflow),
            WireFrame::SnapshotReq(SnapshotReqFrame {
                request_id: 42,
                flags: 0,
            }),
            WireFrame::SnapshotResp(SnapshotRespChunk {
                request_id: 42,
                chunk_index: 0,
                is_last: true,
                instance_id: 999,
                committed_watermark: 100,
                daemon_pid: 444,
                started_at_ms: 1_700_000_000_000,
                is_admin: false,
                client_uid: 1000,
                processes: vec![ProcessInfo {
                    key: ProcessKey::new(1245, 2000),
                    parent: None,
                    name: String::from("firefox"),
                    exe_path: String::from("/usr/bin/firefox"),
                    end_time: None,
                    uid: Some(1000),
                }],
                active_flows: vec![sample_flow.clone()],
            }),
            WireFrame::HistoryReq(HistoryReqFrame {
                request_id: 43,
                query: HistoryQuery::default(),
            }),
            WireFrame::HistoryResp(HistoryRespChunk {
                request_id: 43,
                chunk_index: 0,
                is_last: true,
                is_admin: true,
                interface_rollups_restricted: false,
                closed_flows: vec![sample_flow],
                process_hourly: vec![ProcessBandwidthRollup {
                    db_process_id: 5,
                    process_key: Some(ProcessKey::new(1245, 2000)),
                    uid: Some(0),
                    process_name: Some(String::from("rootproc")),
                    bucket_timestamp_ms: 3_600_000,
                    upload_bytes: 500,
                    download_bytes: 600,
                    flow_count: 3,
                }],
                process_daily: vec![],
                interface_hourly: vec![InterfaceBandwidthRollup {
                    interface_name: String::from("eth0"),
                    bucket_timestamp_ms: 3_600_000,
                    tx_bytes: 500,
                    rx_bytes: 600,
                    tx_packets: 10,
                    rx_packets: 20,
                }],
                interface_daily: vec![],
            }),
            WireFrame::RpcError(RpcErrorFrame {
                request_id: 44,
                code: RpcErrorCode::InvalidRequest,
                message: String::from("bad flags"),
            }),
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

        let snap_req_bytes = encode_snapshot_req(7, 0);
        let (decoded_snap, _) = decode_framed_bytes(&snap_req_bytes).unwrap();
        assert_eq!(
            decoded_snap,
            WireFrame::SnapshotReq(SnapshotReqFrame {
                request_id: 7,
                flags: 0
            })
        );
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
