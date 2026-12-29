//! GameCube Audio (`.ast`, `.baa`) and Video (`.thp`) Header Analyzer & Indexer.

use serde::Serialize;

#[derive(Debug, Clone, Serialize)]
pub struct AstTrackInfo {
    pub path: String,
    pub sample_rate: u32,
    pub channels: u16,
    pub codec: String,
    pub sample_count: u32,
    pub looped: bool,
    pub duration_secs: f32,
}

#[derive(Debug, Clone, Serialize)]
pub struct ThpMovieInfo {
    pub path: String,
    pub width: u32,
    pub height: u32,
    pub fps: f32,
    pub frame_count: u32,
    pub has_audio: bool,
}

#[derive(Debug, Clone, Default, Serialize)]
pub struct MediaIndex {
    pub ast_tracks: Vec<AstTrackInfo>,
    pub thp_movies: Vec<ThpMovieInfo>,
    pub baa_archives: Vec<String>,
}

/// Parse a Nintendo `STRM` (`.ast`) streaming audio header (64 bytes).
pub fn parse_ast_header(path: &str, data: &[u8]) -> Option<AstTrackInfo> {
    if data.len() < 0x40 || &data[0..4] != b"STRM" {
        return None;
    }
    let fmt = u16::from_be_bytes([data[8], data[9]]);
    let channels = u16::from_be_bytes([data[12], data[13]]).max(1);
    let looped = u16::from_be_bytes([data[14], data[15]]) != 0;
    let sample_rate = u32::from_be_bytes([data[16], data[17], data[18], data[19]]).max(1);
    let sample_count = u32::from_be_bytes([data[20], data[21], data[22], data[23]]);

    let codec = match fmt {
        0 => "GC-AFC-ADPCM4".to_string(),
        1 => "PCM16-BE".to_string(),
        other => format!("FMT-{other}"),
    };
    let duration_secs = sample_count as f32 / sample_rate as f32;

    Some(AstTrackInfo {
        path: path.to_string(),
        sample_rate,
        channels,
        codec,
        sample_count,
        looped,
        duration_secs,
    })
}

/// Parse a Nintendo `THP\0` movie header (48+ bytes + component header).
pub fn parse_thp_header(path: &str, data: &[u8]) -> Option<ThpMovieInfo> {
    if data.len() < 0x30 || &data[0..4] != b"THP\0" {
        return None;
    }
    let fps = f32::from_bits(u32::from_be_bytes([data[16], data[17], data[18], data[19]]));
    let frame_count = u32::from_be_bytes([data[20], data[21], data[22], data[23]]);
    let comp_off = u32::from_be_bytes([data[32], data[33], data[34], data[35]]) as usize;

    let mut width = 640u32;
    let mut height = 480u32;
    let mut has_audio = false;

    if comp_off + 20 <= data.len() {
        let num_comps = u32::from_be_bytes([
            data[comp_off],
            data[comp_off + 1],
            data[comp_off + 2],
            data[comp_off + 3],
        ]) as usize;
        let types = &data[comp_off + 4..comp_off + 20];
        let mut cursor = comp_off + 20;
        for &t in types.iter().take(num_comps.min(16)) {
            if t == 0 && cursor + 8 <= data.len() {
                width = u32::from_be_bytes(data[cursor..cursor + 4].try_into().ok()?);
                height = u32::from_be_bytes(data[cursor + 4..cursor + 8].try_into().ok()?);
                cursor += 12;
            } else if t == 1 {
                has_audio = true;
                cursor += 16;
            }
        }
    }

    Some(ThpMovieInfo {
        path: path.to_string(),
        width,
        height,
        fps,
        frame_count,
        has_audio,
    })
}
