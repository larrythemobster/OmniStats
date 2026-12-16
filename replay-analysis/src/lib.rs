use std::ffi::{c_char, CString};
use std::panic::{catch_unwind, AssertUnwindSafe};

use boxcars::{HeaderProp, ParserBuilder, RemoteId};
use serde_json::{json, Value};
use subtr_actor::StatsCollector;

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
    let mut totals: Vec<Totals> = roster.iter().map(|_| Totals::default()).collect();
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
            })
        })
        .collect();
    Ok(json!({
        "match_guid": header_str(&meta.all_headers, "MatchGUID").unwrap_or_default(),
        "players": players,
    }))
}

/// Returns a NUL-terminated JSON document: the analysis, or `{"error": "..."}`.
/// Free it with `omni_replay_free`.
///
/// # Safety
/// `data` must point to `len` readable bytes.
#[no_mangle]
pub unsafe extern "C" fn omni_replay_analyze_boost(data: *const u8, len: usize) -> *mut c_char {
    let result = catch_unwind(AssertUnwindSafe(|| {
        if data.is_null() {
            return Err("no data".to_owned());
        }
        analyze(std::slice::from_raw_parts(data, len))
    }));
    let value = match result {
        Ok(Ok(v)) => v,
        Ok(Err(e)) => json!({ "error": e }),
        Err(_) => json!({ "error": "parser panicked" }),
    };
    CString::new(value.to_string()).map_or(std::ptr::null_mut(), CString::into_raw)
}

/// # Safety
/// `ptr` must come from `omni_replay_analyze_boost` and be freed once.
#[no_mangle]
pub unsafe extern "C" fn omni_replay_free(ptr: *mut c_char) {
    if !ptr.is_null() {
        drop(CString::from_raw(ptr));
    }
}
