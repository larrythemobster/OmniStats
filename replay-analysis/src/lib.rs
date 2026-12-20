use std::ffi::{c_char, CString};
use std::panic::{catch_unwind, AssertUnwindSafe};

use boxcars::{Attribute, Frame, HeaderProp, ParserBuilder, RemoteId, Replay};
use serde_json::{json, Value};
use subtr_actor::boost_pad_locations::boost_pad_layout_for_arena;
use subtr_actor::{ArenaGeometry, BoostPadSize, PositioningStats, RotationPlayerStats, StatsCollector};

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

fn header_guid(headers: &[(String, HeaderProp)]) -> Option<&str> {
    headers.iter().find_map(|(key, value)| match value {
        HeaderProp::Str(s) | HeaderProp::Name(s) if key.eq_ignore_ascii_case("MatchGUID") && !s.is_empty() => Some(s.as_str()),
        _ => None,
    })
}

fn is_guid_property(name: &str) -> bool {
    name.eq_ignore_ascii_case("ProjectX.GRI_X:MatchGuid")
}

// The header's Id identifies the recording, not the match shared by both teams.
fn replicated_guid<'a>(objects: &[String], frames: &'a [Frame]) -> Option<&'a str> {
    frames.iter().flat_map(|f| &f.updated_actors).find_map(|update| {
        let Attribute::String(value) = &update.attribute else { return None };
        let name = objects.get(usize::from(update.object_id))?;
        (is_guid_property(name) && !value.is_empty()).then_some(value.as_str())
    })
}

fn replay_guid(replay: &Replay) -> &str {
    header_guid(&replay.properties)
        .or_else(|| replicated_guid(&replay.objects, &replay.network_frames.as_ref()?.frames))
        .unwrap_or_default()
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

impl Totals {
    fn record(&mut self, pads: &[Pad], event: &Value) {
        let big = event["pad_type"] == "big";
        let position = &event["player_position"];
        let pad = position[0].as_f64().zip(position[1].as_f64())
            .and_then(|(x, y)| nearest_pad(pads, x as f32, y as f32, big));
        // A boost jump alone can be a delayed state correction far from any pickup.
        if pad.is_none() && event["detection"] == "inferred_only" {
            return;
        }
        if let Some(index) = pad {
            self.pad_taken[index] += 1;
        }
        let stolen = u32::from(event["is_steal"] == true);
        if big {
            self.big += 1;
            self.stolen_big += stolen;
        } else {
            self.small += 1;
            self.stolen_small += stolen;
        }
    }
}

fn take_player_stats(module: &mut Value, id: &Value) -> Option<Value> {
    let entry = module.get_mut("player_stats")?.as_array_mut()?.iter_mut()
        .find(|entry| entry.get("player_id") == Some(id))?;
    Some(entry.get_mut("stats")?.take())
}

fn positioning(p: PositioningStats, rotation: Option<RotationPlayerStats>) -> Option<Value> {
    if p.tracked_time <= 0.0 {
        return None;
    }
    let mut result = json!({
        "trackedSeconds": p.tracked_time,
        "avgBallDistance": p.sum_distance_to_ball / p.tracked_time,
        "mostBackSeconds": p.time_most_back,
        "mostForwardSeconds": p.time_most_forward,
        "midRoleSeconds": p.time_mid_role,
        "thirdSeconds": [p.time_defensive_zone, p.time_neutral_zone, p.time_offensive_zone],
        "behindBallSeconds": p.time_behind_ball,
        "levelWithBallSeconds": p.time_level_with_ball,
        "inFrontOfBallSeconds": p.time_in_front_of_ball,
        "shadowDefenseSeconds": p.time_shadow_defense,
        "closestToBallTeamSeconds": p.time_closest_to_ball_team,
    });
    let with_teammates = p.tracked_time - p.time_no_teammates;
    if with_teammates > 0.0 {
        result["avgTeammateDistance"] = json!(p.sum_distance_to_teammates / with_teammates);
    }
    if let Some(r) = rotation.filter(|r| r.active_game_time > 0.0) {
        result["rotationSeconds"] = json!(r.active_game_time);
        result["firstManSeconds"] = json!(r.time_first_man);
        result["secondManSeconds"] = json!(r.time_second_man);
        result["thirdManSeconds"] = json!(r.time_third_man);
        result["ambiguousRoleSeconds"] = json!(r.time_ambiguous_role);
        result["becameFirstManCount"] = json!(r.became_first_man_count);
    }
    Some(result)
}

pub fn analyze(bytes: &[u8]) -> Result<Value, String> {
    let replay = ParserBuilder::new(bytes)
        .must_parse_network_data()
        .on_error_check_crc()
        .parse()
        .map_err(|e| format!("parse: {e}"))?;
    let stats = StatsCollector::with_builtin_module_names(["boost", "positioning", "rotation"])
        .and_then(|c| c.get_stats(&replay))
        .map_err(|e| format!("analyze: {e:?}"))?;
    let meta = &stats.replay_meta;
    let arena = ArenaGeometry::for_replay_headers(&meta.all_headers);
    let pads: Vec<Pad> = boost_pad_layout_for_arena(arena.as_ref())
        .iter()
        .map(|(position, size)| Pad { x: position.x, y: position.y, big: *size == BoostPadSize::Big })
        .collect();
    let mut value = serde_json::to_value(&stats).map_err(|e| format!("serialize: {e}"))?;
    let events = value
        .pointer("/modules/boost/pickup_events")
        .and_then(Value::as_array)
        .ok_or("missing boost pickups")?;

    let roster: Vec<_> = meta
        .team_zero
        .iter()
        .map(|p| (p, 0))
        .chain(meta.team_one.iter().map(|p| (p, 1)))
        .map(|(p, team)| (p, team, json!(p.remote_id)))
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
        let Some(index) = roster.iter().position(|(_, _, id)| event.get("player_id") == Some(id)) else {
            continue;
        };
        totals[index].record(&pads, event);
    }

    let modules = &mut value["modules"];
    let mut players = Vec::with_capacity(roster.len());
    for ((p, team, remote_id), t) in roster.into_iter().zip(totals) {
        let (platform, id) = platform_id(&p.remote_id).unwrap_or_default();
        let mut player = json!({
            "name": p.name, "team": team, "platform": platform, "id": id,
            "big": t.big, "small": t.small,
            "stolen_big": t.stolen_big, "stolen_small": t.stolen_small,
            "pad_taken": t.pad_taken,
        });
        if let Some(stats) = take_player_stats(&mut modules["positioning"], &remote_id) {
            let position = serde_json::from_value(stats).map_err(|e| format!("positioning: {e}"))?;
            let rotation = take_player_stats(&mut modules["rotation"], &remote_id)
                .map(serde_json::from_value)
                .transpose()
                .map_err(|e| format!("rotation: {e}"))?;
            if let Some(data) = positioning(position, rotation) {
                player["positioning"] = data;
            }
        }
        players.push(player);
    }
    let pad_layout: Vec<Value> = pads
        .iter()
        .map(|p| json!([p.x.round() as i32, p.y.round() as i32, u8::from(p.big)]))
        .collect();
    Ok(json!({
        "match_guid": replay_guid(&replay),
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
    if let Some(guid) = header_guid(&replay.properties) {
        return Ok(guid.to_owned());
    }
    if !replay.objects.iter().any(|name| is_guid_property(name)) {
        return Ok(String::new());
    }
    drop(replay);
    let replay = ParserBuilder::new(bytes)
        .must_parse_network_data()
        .on_error_check_crc()
        .parse()
        .map_err(|e| format!("parse: {e}"))?;
    Ok(replay_guid(&replay).to_owned())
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

/// Returns `{"match_guid": "..."}` or `{"error": "..."}` without computing player stats.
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

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn match_identity_ignores_recording_id_and_unrelated_network_strings() {
        use boxcars::{ActorId, ObjectId, StreamId, UpdatedAttribute};

        let mut headers = vec![("Id".into(), HeaderProp::Str("recording".into()))];
        assert_eq!(header_guid(&headers), None);
        headers.push(("MatchGuid".into(), HeaderProp::Str("header".into())));
        assert_eq!(header_guid(&headers), Some("header"));

        let update = |index, value: &str| UpdatedAttribute {
            actor_id: ActorId(1),
            stream_id: StreamId(0),
            object_id: ObjectId(index),
            attribute: Attribute::String(value.into()),
        };
        let mut frame = Frame {
            time: 0.0,
            delta: 0.0,
            new_actors: vec![],
            deleted_actors: vec![],
            updated_actors: vec![update(0, "display name"), update(1, ""), update(-1, "invalid")],
        };
        for name in ["ProjectX.GRI_X:MatchGUID", "ProjectX.GRI_X:MatchGuid"] {
            let objects = ["Engine.PlayerReplicationInfo:PlayerName".into(), name.into()];
            assert_eq!(replicated_guid(&objects, std::slice::from_ref(&frame)), None);
            frame.updated_actors.push(update(1, "match"));
            assert_eq!(replicated_guid(&objects, std::slice::from_ref(&frame)), Some("match"));
            frame.updated_actors.pop();
        }
    }

    #[test]
    fn boost_jumps_need_a_nearby_pad_of_the_right_size() {
        let pads = [Pad { x: 0.0, y: 0.0, big: false }, Pad { x: 1500.0, y: 0.0, big: true }];
        let mut counts = Totals { pad_taken: vec![0, 0], ..Totals::default() };
        let mut pickup = json!({"pad_type":"big", "detection":"inferred_only", "is_steal":true, "player_position":[0,0,0]});
        counts.record(&pads, &pickup);
        pickup["player_position"] = json!([1530, 20, 0]);
        counts.record(&pads, &pickup);
        assert_eq!((counts.big, counts.stolen_big), (1, 1));
        assert_eq!(counts.pad_taken, [0, 1]);

        pickup["detection"] = json!("reported_only");
        pickup["player_position"] = Value::Null;
        counts.record(&pads, &pickup);
        assert_eq!(counts.big, 2);
        assert_eq!(counts.pad_taken, [0, 1]);
    }

    #[test]
    fn spacing_uses_only_time_with_teammates() {
        assert!(positioning(PositioningStats::default(), None).is_none());
        let mut stats = PositioningStats {
            tracked_time: 12.0,
            time_no_teammates: 12.0,
            sum_distance_to_ball: 12000.0,
            ..Default::default()
        };
        let solo = positioning(stats.clone(), None).unwrap();
        assert!(solo.get("avgTeammateDistance").is_none());
        assert!(solo.get("rotationSeconds").is_none());
        assert_eq!(solo["avgBallDistance"], 1000.0);

        stats.time_no_teammates = 4.0;
        stats.sum_distance_to_teammates = 20000.0;
        let team = positioning(stats, None).unwrap();
        assert_eq!(team["avgTeammateDistance"], 2500.0);
    }
}
