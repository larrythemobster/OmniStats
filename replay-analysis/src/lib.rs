use std::ffi::{c_char, CString};
use std::panic::{catch_unwind, AssertUnwindSafe};

use boxcars::{HeaderProp, ParserBuilder, RemoteId};
use serde_json::{json, Value};
use subtr_actor::boost_pad_locations::boost_pad_layout_for_arena;
use subtr_actor::{ArenaGeometry, BoostPadSize, StatsCollector};

const SNAP_MAX_DISTANCE: f32 = 600.0;

fn platform_id(id: &RemoteId) -> Option<(&'static str, String)> {
    match id {
        RemoteId::Steam(v) => Some(("Steam", v.to_string())),
        RemoteId::Epic(v) => Some(("Epic", v.clone())),
        RemoteId::Xbox(v) => Some(("XboxOne", v.to_string())),
        RemoteId::PlayStation(v) => Some(("PS4", v.online_id.to_string())),
        RemoteId::PsyNet(v) => Some(("PS4", v.online_id.to_string())),
        RemoteId::Switch(v) => Some(("Switch", v.online_id.to_string())),
        _ => None,
    }
}

fn header_str(headers: &[(String, HeaderProp)], key: &str) -> Option<String> {
    headers.iter().find(|(k, _)| k == key).and_then(|(_, v)| match v {
        HeaderProp::Str(s) | HeaderProp::Name(s) => Some(s.clone()),
        _ => None,
    })
}

#[derive(Default)]
struct Totals {
    big: u32,
    small: u32,
    stolen_big: u32,
    stolen_small: u32,
    pad_taken: Vec<u32>,
}

struct Pad {
    x: f32,
    y: f32,
    big: bool,
}

impl Pad {
    fn distance(&self, x: f32, y: f32) -> f32 {
        (self.x - x).hypot(self.y - y)
    }
}

fn nearest_pad(pads: &[Pad], x: f32, y: f32, big: bool) -> Option<usize> {
    pads.iter()
        .enumerate()
        .filter(|(_, p)| p.big == big)
        .map(|(i, p)| (i, p.distance(x, y)))
        .filter(|(_, d)| *d <= SNAP_MAX_DISTANCE)
        .min_by(|a, b| a.1.total_cmp(&b.1))
        .map(|(i, _)| i)
}

pub fn analyze(bytes: &[u8]) -> Result<Value, String> {
    let replay = ParserBuilder::new(bytes)
        .must_parse_network_data()
        .on_error_check_crc()
        .parse()
        .map_err(|e| format!("parse: {e}"))?;
    let stats = StatsCollector::with_builtin_module_names(["boost"])
        .and_then(|c| c.get_stats(&replay))
        .map_err(|e| format!("analyze: {e:?}"))?;
    let meta = &stats.replay_meta;
    let arena = ArenaGeometry::for_replay_headers(&meta.all_headers);
    let pads: Vec<Pad> = boost_pad_layout_for_arena(arena.as_ref())
        .iter()
        .map(|(position, size)| Pad { x: position.x, y: position.y, big: *size == BoostPadSize::Big })
        .collect();
    let value = serde_json::to_value(&stats).map_err(|e| format!("serialize: {e}"))?;
    let events = value
        .pointer("/modules/boost/pickup_events")
        .and_then(Value::as_array)
        .ok_or("missing boost pickups")?;

    let roster: Vec<_> = meta
        .team_zero
        .iter()
        .map(|p| (p, 0))
        .chain(meta.team_one.iter().map(|p| (p, 1)))
        .collect();
    let mut totals: Vec<Totals> = roster
        .iter()
        .map(|_| Totals { pad_taken: vec![0; pads.len()], ..Totals::default() })
        .collect();
    for event in events {
        // Kickoff countdowns and dead-ball refills are not real collections.
        if event.get("activity").and_then(Value::as_str) != Some("active") {
            continue;
        }
        let Some(index) = roster.iter().position(|(p, _)| {
            serde_json::to_value(&p.remote_id).ok().as_ref() == event.get("player_id")
        }) else {
            continue;
        };
        let big = event.get("pad_type").and_then(Value::as_str) == Some("big");
        let steal = event.get("is_steal").and_then(Value::as_bool).unwrap_or(false);
        let t = &mut totals[index];
        if big { t.big += 1 } else { t.small += 1 }
        let position = event.get("player_position").and_then(Value::as_array);
        let coord = |i: usize| position.and_then(|p| p.get(i)).and_then(Value::as_f64).map(|v| v as f32);
        if let (Some(x), Some(y)) = (coord(0), coord(1)) {
            if let Some(pad) = nearest_pad(&pads, x, y, big) {
                t.pad_taken[pad] += 1;
            }
        }
        if steal {
            if big { t.stolen_big += 1 } else { t.stolen_small += 1 }
        }
    }

    let players: Vec<Value> = roster
        .iter()
        .zip(totals)
        .map(|((p, team), t)| {
            let (platform, id) = platform_id(&p.remote_id).unwrap_or(("", String::new()));
            json!({
                "name": p.name, "team": team, "platform": platform, "id": id,
                "big": t.big, "small": t.small,
                "stolen_big": t.stolen_big, "stolen_small": t.stolen_small,
                "pad_taken": t.pad_taken,
            })
        })
        .collect();
    let pad_layout: Vec<Value> = pads
        .iter()
        .map(|p| json!([p.x.round() as i32, p.y.round() as i32, u8::from(p.big)]))
        .collect();
    Ok(json!({
        "match_guid": header_str(&meta.all_headers, "MatchGUID").unwrap_or_default(),
        "pads": pad_layout,
        "players": players,
    }))
}

pub fn match_guid(bytes: &[u8]) -> Result<String, String> {
    let replay = ParserBuilder::new(bytes)
        .never_parse_network_data()
        .never_check_crc()
        .parse()
        .map_err(|e| format!("parse: {e}"))?;
    Ok(header_str(&replay.properties, "MatchGUID").unwrap_or_default())
}

fn into_c_json(result: std::thread::Result<Result<Value, String>>) -> *mut c_char {
    let value = match result {
        Ok(Ok(v)) => v,
        Ok(Err(e)) => json!({ "error": e }),
        Err(_) => json!({ "error": "parser panicked" }),
    };
    CString::new(value.to_string()).map_or(std::ptr::null_mut(), CString::into_raw)
}

/// Returns a NUL-terminated JSON document: the analysis, or `{"error": "..."}`.
/// Free it with `omni_replay_free`.
///
/// # Safety
/// `data` must point to `len` readable bytes.
#[no_mangle]
pub unsafe extern "C" fn omni_replay_analyze_boost(data: *const u8, len: usize) -> *mut c_char {
    into_c_json(catch_unwind(AssertUnwindSafe(|| {
        if data.is_null() {
            return Err("no data".to_owned());
        }
        analyze(std::slice::from_raw_parts(data, len))
    })))
}

/// Reads only the replay header. Returns `{"match_guid": "..."}` or `{"error": "..."}`.
/// Free it with `omni_replay_free`.
///
/// # Safety
/// `data` must point to `len` readable bytes.
#[no_mangle]
pub unsafe extern "C" fn omni_replay_match_guid(data: *const u8, len: usize) -> *mut c_char {
    into_c_json(catch_unwind(AssertUnwindSafe(|| {
        if data.is_null() {
            return Err("no data".to_owned());
        }
        match_guid(std::slice::from_raw_parts(data, len)).map(|guid| json!({ "match_guid": guid }))
    })))
}

/// # Safety
/// `ptr` must come from an `omni_replay_*` function and be freed once.
#[no_mangle]
pub unsafe extern "C" fn omni_replay_free(ptr: *mut c_char) {
    if !ptr.is_null() {
        drop(CString::from_raw(ptr));
    }
}
