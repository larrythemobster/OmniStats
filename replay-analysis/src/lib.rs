use std::collections::HashMap;
use std::ffi::{c_char, CString};
use std::panic::{catch_unwind, AssertUnwindSafe};

use boxcars::{Attribute, Frame, HeaderProp, ParserBuilder, RemoteId, Replay};
use serde_json::{json, Value};
use subtr_actor::boost_pad_locations::boost_pad_layout_for_arena;
use subtr_actor::stats::analysis_graph::AnalysisGraph;
use subtr_actor::{
    boost_amount_to_percent, AirDribbleCalculator, ArenaGeometry, BeatenToBallCalculator,
    BoostCalculator, BoostPadSize, BoostPickupActivity, BoostPickupDetection, BoostPickupPadType,
    CeilingShotCalculator, DodgeResetCalculator, FiftyFiftyCalculator, FlickCalculator,
    GoalContextEvent, GoalContextPosition, GoalPlayerContext, HalfFlipCalculator, KickoffCalculator,
    KickoffEvent, KickoffOutcome, KickoffSpawnPosition, MatchStatsCalculator, PositioningStats,
    RotationPlayerStats, SpeedFlipCalculator, StatsCollector, StatsFrameResolution, TouchCalculator,
    WavedashCalculator, WhiffCalculator, WhiffEventKind,
};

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
    fn record(&mut self, pads: &[Pad], position: Option<[f32; 3]>, kind: BoostPickupPadType,
              detection: BoostPickupDetection, steal: bool) {
        let big = kind == BoostPickupPadType::Big;
        let pad = position.and_then(|[x, y, _]| nearest_pad(pads, x, y, big));
        // A boost jump alone can be a delayed state correction far from any pickup.
        if pad.is_none() && detection == BoostPickupDetection::InferredOnly {
            return;
        }
        if let Some(index) = pad {
            self.pad_taken[index] += 1;
        }
        let stolen = u32::from(steal);
        if big {
            self.big += 1;
            self.stolen_big += stolen;
        } else {
            self.small += 1;
            self.stolen_small += stolen;
        }
    }
}

const MOMENT_LEAD_SECONDS: f32 = 4.0;

// Seconds, game clock and overtime for every replay frame.
struct Timeline(Vec<(f32, i32, bool)>);

impl Timeline {
    fn new(replay: &Replay) -> Self {
        let object = |name: &str| replay.objects.iter().position(|o| o == name);
        let clock_id = object("TAGame.GameEvent_Soccar_TA:SecondsRemaining");
        let overtime_id = object("TAGame.GameEvent_Soccar_TA:bOverTime");
        let (mut clock, mut overtime) = (300, false);
        let frames = replay.network_frames.as_ref().map_or(&[][..], |n| &n.frames);
        Self(frames.iter().map(|frame| {
            for update in &frame.updated_actors {
                let id = Some(usize::from(update.object_id));
                match update.attribute {
                    Attribute::Int(value) if id == clock_id => clock = value,
                    Attribute::Boolean(value) if id == overtime_id => overtime = value,
                    _ => {}
                }
            }
            (frame.time, clock, overtime)
        }).collect())
    }

    // Adds the clock at `frame` and the frame to start watching from.
    fn mark(&self, frame: usize, mut play: Value) -> Value {
        if let Some(&(time, clock, overtime)) = self.0.get(frame) {
            play["f"] = json!(self.0.partition_point(|f| f.0 < time - MOMENT_LEAD_SECONDS));
            play["c"] = json!(clock);
            if overtime {
                play["ot"] = json!(true);
            }
        }
        play
    }
}

const COMMIT_WINDOW_SECONDS: f32 = 0.5;
const COMMIT_MERGE_SECONDS: f32 = 1.0;

#[derive(Clone, Copy)]
struct Commit<'a> {
    player: &'a RemoteId,
    blue: bool,
    time: f32,
    frame: usize,
    touch: bool,
}

struct CommitCount {
    plays: Vec<(usize, &'static str)>,
    last: f32,
}

type TeamCommits<'a> = HashMap<&'a RemoteId, CommitCount>;

fn double_commits<'a>(
    mut events: Vec<Commit<'a>>,
    is_kickoff: impl Fn(f32) -> bool,
) -> TeamCommits<'a> {
    events.retain(|e| !is_kickoff(e.time));
    events.sort_unstable_by(|a, b| a.time.total_cmp(&b.time));
    let mut counts = TeamCommits::new();
    for miss in events.iter().filter(|e| !e.touch) {
        let start = events.partition_point(|e| e.time < miss.time - COMMIT_WINDOW_SECONDS);
        let end = events.partition_point(|e| e.time <= miss.time + COMMIT_WINDOW_SECONDS);
        let nearby = &events[start..end];
        // A late miss marker can belong to a successful pass or follow-up.
        if nearby.iter().any(|e| e.touch && e.player == miss.player) {
            continue;
        }
        for other in nearby {
            if miss.blue != other.blue || miss.player == other.player {
                continue;
            }
            let roles = if other.touch { ["commit_missed", "commit_touched"] } else { ["commit_both_missed"; 2] };
            for (player, role) in [miss.player, other.player].into_iter().zip(roles) {
                let tally = counts.entry(player).or_insert(CommitCount { plays: Vec::new(), last: f32::NEG_INFINITY });
                if miss.time - tally.last > COMMIT_MERGE_SECONDS {
                    tally.plays.push((miss.frame, role));
                }
                tally.last = miss.time;
            }
        }
    }
    counts
}

fn team_commits(graph: &AnalysisGraph) -> Option<TeamCommits<'_>> {
    let misses = graph.state::<WhiffCalculator>()?.events();
    let touches = graph.state::<TouchCalculator>()?.events();
    let kickoffs = graph.state::<KickoffCalculator>()?.events();
    let mut events = Vec::with_capacity(misses.len() + touches.len());
    events.extend(misses.iter().filter(|e| matches!(e.kind, WhiffEventKind::Whiff | WhiffEventKind::DisruptedAttempt))
        .map(|e| Commit { player: &e.player, blue: e.is_team_0, time: e.time, frame: e.frame, touch: false }));
    events.extend(touches.iter().map(|e| Commit {
        player: &e.player, blue: e.is_team_0, time: e.time, frame: e.frame, touch: true,
    }));
    Some(double_commits(events, |time| kickoffs.iter().any(|k| (k.start_time..=k.end_time).contains(&time))))
}

fn kickoff(event: &KickoffEvent, id: &RemoteId, blue: bool) -> Option<Value> {
    let taker = if blue { &event.team_zero_taker } else { &event.team_one_taker }.as_ref()?;
    if &taker.player != id {
        return None;
    }
    use KickoffSpawnPosition::*;
    let spawn = match taker.spawn_position {
        Center => "center",
        OffCenterLeft | OffCenterRight => "off_center",
        DiagonalLeft | DiagonalRight => "diagonal",
        Unknown => return None,
    };
    let outcome = match event.outcome {
        KickoffOutcome::Unknown => return None,
        KickoffOutcome::Neutral => "neutral",
        KickoffOutcome::TeamZeroWin if blue => "win",
        KickoffOutcome::TeamOneWin if !blue => "win",
        _ => "loss",
    };
    Some(json!({"spawn": spawn, "approach": taker.approach.as_label_value(), "outcome": outcome}))
}

fn defender_snapshot(
    time: f32, ball: GoalContextPosition, players: &[GoalPlayerContext], id: &RemoteId, blue: bool,
) -> Option<Value> {
    let defender = players.iter().find(|p| &p.player == id && p.is_team_0 == blue)?;
    let position = defender.position?;
    let ahead = |p: GoalContextPosition| if blue { p.y > ball.y } else { p.y < ball.y };
    let team_ahead = players.iter().filter(|p| p.is_team_0 == blue).filter_map(|p| p.position).all(ahead);
    let mut result = json!({
        "t": time, "x": position.x.round() as i32, "y": position.y.round() as i32,
        "ballX": ball.x.round() as i32, "ballY": ball.y.round() as i32,
        "lastBack": defender.is_most_back, "aheadOfBall": ahead(position), "teamAhead": team_ahead,
    });
    if let Some(amount) = defender.boost_amount {
        result["boost"] = json!(boost_amount_to_percent(amount).clamp(0.0, 100.0).round() as u8);
    }
    Some(result)
}

fn goal_against(goal: &GoalContextEvent, id: &RemoteId, blue: bool, timeline: &Timeline) -> Option<Value> {
    if goal.scoring_team_is_team_0 == blue {
        return None;
    }
    if let Some(shot) = &goal.scorer_last_touch {
        Some(timeline.mark(shot.frame, defender_snapshot(shot.time, shot.ball_position?, &shot.players, id, blue)?))
    } else {
        Some(timeline.mark(goal.frame, defender_snapshot(goal.time, goal.ball_position?, &goal.players, id, blue)?))
    }
}

fn plays(graph: &AnalysisGraph, id: &RemoteId, blue: bool, position: &PositioningStats,
         commits: Option<&TeamCommits<'_>>, timeline: &Timeline) -> Value {
    let mut result = json!({});
    let mut moments = Vec::new();
    if let Some(counts) = commits.filter(|_| position.tracked_time > position.time_no_teammates) {
        let commits = counts.get(id).map_or(&[][..], |tally| &tally.plays);
        result["doubleCommits"] = json!(commits.len());
        moments.extend(commits.iter().map(|&(frame, role)| timeline.mark(frame, json!({"k": role}))));
    }
    if let Some(calc) = graph.state::<WhiffCalculator>() {
        let before = moments.len();
        moments.extend(calc.events().iter().filter(|e| &e.player == id && e.kind == WhiffEventKind::Whiff)
            .map(|e| timeline.mark(e.frame, json!({"k": "whiff"}))));
        result["whiffs"] = json!(moments.len() - before);
    }
    result["moments"] = Value::Array(moments);
    if let Some(calc) = graph.state::<FiftyFiftyCalculator>() {
        let mut counts = [0u32; 3];
        for event in calc.events().iter().filter(|e| !e.is_kickoff) {
            let player = if blue { &event.team_zero_player } else { &event.team_one_player };
            if player.as_ref() == Some(id) {
                let index = match event.winning_team_is_team_0 {
                    Some(winner) if winner == blue => 0,
                    Some(_) => 1,
                    None => 2,
                };
                counts[index] += 1;
            }
        }
        for (key, count) in ["fiftyWins", "fiftyLosses", "fiftyNeutral"].into_iter().zip(counts) {
            result[key] = json!(count);
        }
    }
    if let Some(calc) = graph.state::<KickoffCalculator>() {
        result["kickoffs"] = calc.events().iter().filter_map(|e| kickoff(e, id, blue)).collect();
    }
    if let Some(calc) = graph.state::<MatchStatsCalculator>() {
        result["goalsAgainst"] = calc.goal_context_events().iter().filter_map(|g| goal_against(g, id, blue, timeline)).collect();
    }
    if let Some(calc) = graph.state::<BeatenToBallCalculator>() {
        result["beatenToBall"] = json!(calc.events().iter().filter(|e| &e.player == id).count());
    }
    if let Some(calc) = graph.state::<SpeedFlipCalculator>() {
        result["speedFlips"] = json!(calc.events().iter().filter(|e| &e.player == id).count());
    }
    if let Some(calc) = graph.state::<HalfFlipCalculator>() {
        result["halfFlips"] = json!(calc.events().iter().filter(|e| &e.player == id).count());
    }
    if let Some(calc) = graph.state::<WavedashCalculator>() {
        result["wavedashes"] = json!(calc.events().iter().filter(|e| &e.player == id).count());
    }
    if let Some(calc) = graph.state::<FlickCalculator>() {
        result["flicks"] = json!(calc.events().iter().filter(|e| &e.player == id).count());
    }
    if let Some(calc) = graph.state::<DodgeResetCalculator>() {
        result["flipResets"] = json!(calc.confirmed_flip_reset_events().iter().filter(|e| &e.player == id).count());
    }
    if let Some(calc) = graph.state::<AirDribbleCalculator>() {
        result["airDribbles"] = json!(calc.events().iter().filter(|e| &e.player_id == id).count());
    }
    if let Some(calc) = graph.state::<CeilingShotCalculator>() {
        result["ceilingShots"] = json!(calc.events().iter().filter(|e| &e.player == id).count());
    }
    result
}

fn positioning(p: &PositioningStats, rotation: Option<&RotationPlayerStats>) -> Option<Value> {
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
    let stats = StatsCollector::with_builtin_module_names([
        "boost", "positioning", "rotation", "whiff", "beaten_to_ball", "fifty_fifty", "kickoff",
        "speed_flip", "half_flip", "wavedash", "flick", "flip_reset", "air_dribble",
        "ceiling_shot", "core", "touch",
    ])
        // Only the final typed state is needed, not periodic snapshots or module JSON.
        .and_then(|c| c.with_frame_resolution(StatsFrameResolution::TimeStep { seconds: f32::MAX })
            .get_sampled_data(&replay, |_| Ok(())))
        .map_err(|e| format!("analyze: {e:?}"))?;
    let meta = &stats.replay_meta;
    let arena = ArenaGeometry::for_replay_headers(&meta.all_headers);
    let pads: Vec<Pad> = boost_pad_layout_for_arena(arena.as_ref())
        .iter()
        .map(|(position, size)| Pad { x: position.x, y: position.y, big: *size == BoostPadSize::Big })
        .collect();
    let graph = stats.graph();
    let timeline = Timeline::new(&replay);
    let projection = stats.projection().map_err(|e| format!("projection: {e:?}"))?;
    let events = graph.state::<BoostCalculator>().ok_or("missing boost pickups")?.pickup_events();
    let positioning_stats = projection.positioning.player_stats();
    let commits = positioning_stats.values().any(|p| p.tracked_time > p.time_no_teammates)
        .then(|| team_commits(graph)).flatten();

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
        if event.activity != BoostPickupActivity::Active {
            continue;
        }
        let Some(index) = roster.iter().position(|(p, _)| p.remote_id == event.player_id) else {
            continue;
        };
        totals[index].record(&pads, event.player_position, event.pad_type, event.detection, event.is_steal);
    }

    let mut players = Vec::with_capacity(roster.len());
    for ((p, team), t) in roster.into_iter().zip(totals) {
        let (platform, id) = platform_id(&p.remote_id).unwrap_or_default();
        let mut player = json!({
            "name": p.name, "team": team, "platform": platform, "id": id,
            "big": t.big, "small": t.small,
            "stolen_big": t.stolen_big, "stolen_small": t.stolen_small,
            "pad_taken": t.pad_taken,
        });
        if let Some(position) = positioning_stats.get(&p.remote_id) {
            let rotation = projection.rotation.player_stats().get(&p.remote_id);
            if let Some(data) = positioning(position, rotation) {
                player["plays"] = plays(graph, &p.remote_id, team == 0, position, commits.as_ref(), &timeline);
                player["positioning"] = data;
            }
        }
        players.push(player);
    }
    let pad_layout: Vec<Value> = pads
        .iter()
        .map(|p| json!([p.x.round() as i32, p.y.round() as i32, u8::from(p.big)]))
        .collect();
    let mut result = json!({"match_guid": replay_guid(&replay)});
    result["pads"] = Value::Array(pad_layout);
    result["players"] = Value::Array(players);
    Ok(result)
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
        use BoostPickupDetection::{InferredOnly, ReportedOnly};
        use BoostPickupPadType::Big;
        counts.record(&pads, Some([0.0; 3]), Big, InferredOnly, true);
        counts.record(&pads, Some([1530.0, 20.0, 0.0]), Big, InferredOnly, true);
        assert_eq!((counts.big, counts.stolen_big), (1, 1));
        assert_eq!(counts.pad_taken, [0, 1]);

        counts.record(&pads, None, Big, ReportedOnly, true);
        assert_eq!(counts.big, 2);
        assert_eq!(counts.pad_taken, [0, 1]);
    }

    #[test]
    fn double_commit_credits_both_players_once_per_play() {
        let a = RemoteId::Steam(1);
        let b = RemoteId::Steam(2);
        let miss = Commit { player: &a, blue: true, time: 10.0, frame: 100, touch: false };
        let touch = Commit { player: &b, time: 10.2, frame: 102, touch: true, ..miss };
        let events = vec![
            touch, miss, Commit { time: 10.3, ..touch },
            Commit { time: 15.0, frame: 150, ..miss }, Commit { player: &b, time: 14.8, frame: 148, ..miss },
        ];
        let counts = double_commits(events, |_| false);
        assert_eq!(counts[&a].plays, [(100, "commit_missed"), (148, "commit_both_missed")]);
        assert_eq!(counts[&b].plays, [(100, "commit_touched"), (148, "commit_both_missed")]);
    }

    #[test]
    fn moments_start_before_the_play_and_keep_its_clock() {
        let timeline = Timeline((0..100).map(|i| (3.5 + i as f32 * 0.5, 300 - i, i >= 90)).collect());
        assert_eq!(timeline.mark(50, json!({"k": "whiff"})), json!({"k": "whiff", "f": 42, "c": 250}));
        assert_eq!(timeline.mark(2, json!({})), json!({"f": 0, "c": 298}));
        assert_eq!(timeline.mark(95, json!({}))["ot"], true);
        assert_eq!(timeline.mark(100, json!({})), json!({}));
    }

    #[test]
    fn double_commit_excludes_separate_attempts_passes_opponents_and_kickoffs() {
        let a = RemoteId::Steam(1);
        let b = RemoteId::Steam(2);
        let miss = Commit { player: &a, blue: true, time: 10.0, frame: 0, touch: false };
        let touch = Commit { player: &b, time: 10.2, touch: true, ..miss };
        let pass = Commit { time: 9.95, touch: true, ..miss };
        for events in [
            vec![miss, Commit { time: 11.0, ..touch }],
            vec![pass, touch],
            vec![pass, miss, touch],
            vec![miss, Commit { blue: false, ..touch }],
        ] {
            assert!(double_commits(events, |_| false).is_empty());
        }
        assert!(double_commits(vec![miss, touch], |t| (8.0..=10.5).contains(&t)).is_empty());
    }

    #[test]
    fn solo_omits_double_commits_and_missing_detectors_are_not_zero() {
        let graph = AnalysisGraph::new();
        let id = RemoteId::Steam(1);
        let counts = TeamCommits::new();
        let timeline = Timeline(Vec::new());
        let mut p = PositioningStats { tracked_time: 30.0, time_no_teammates: 30.0, ..Default::default() };
        let solo = plays(&graph, &id, true, &p, Some(&counts), &timeline);
        assert!(solo.get("doubleCommits").is_none());
        p.time_no_teammates = 0.0;
        let team = plays(&graph, &id, true, &p, Some(&counts), &timeline);
        assert_eq!(team["doubleCommits"], 0);
        assert!(team.get("whiffs").is_none());
        assert!(plays(&graph, &id, true, &p, None, &timeline).get("doubleCommits").is_none());
    }

    #[test]
    fn defenders_compare_depth_from_their_own_goal() {
        for blue in [true, false] {
            let direction = if blue { 1.0 } else { -1.0 };
            let ball = GoalContextPosition { x: 25.6, y: 300.0 * direction, z: 0.0 };
            let defender = |id, y| GoalPlayerContext {
                player: RemoteId::Steam(id), is_team_0: blue,
                position: Some(GoalContextPosition { y: y * direction, ..ball }),
                boost_amount: Some(153.0), average_boost_in_leadup: None, min_boost_in_leadup: None,
                is_most_back: id == 2,
            };
            let mut players = [defender(1, 500.0), defender(2, 250.0)];
            let snapshot = |ps: &[GoalPlayerContext], id| {
                defender_snapshot(1.0, ball, ps, &RemoteId::Steam(id), blue).unwrap()
            };
            let first = snapshot(&players, 1);
            assert_eq!(first["aheadOfBall"], true);
            assert_eq!(first["teamAhead"], false);
            assert_eq!(first["boost"], 60);
            assert_eq!(first["y"], (500.0 * direction) as i32);
            assert_eq!(snapshot(&players, 2)["aheadOfBall"], false);
            players[1] = defender(2, 400.0);
            assert_eq!(snapshot(&players, 1)["teamAhead"], true);
            players[1].position = None;
            assert_eq!(snapshot(&players, 1)["teamAhead"], true);
        }
    }

    #[test]
    fn spacing_uses_only_time_with_teammates() {
        assert!(positioning(&PositioningStats::default(), None).is_none());
        let mut stats = PositioningStats {
            tracked_time: 12.0,
            time_no_teammates: 12.0,
            sum_distance_to_ball: 12000.0,
            ..Default::default()
        };
        let solo = positioning(&stats, None).unwrap();
        assert!(solo.get("avgTeammateDistance").is_none());
        assert!(solo.get("rotationSeconds").is_none());
        assert_eq!(solo["avgBallDistance"], 1000.0);

        stats.time_no_teammates = 4.0;
        stats.sum_distance_to_teammates = 20000.0;
        let team = positioning(&stats, None).unwrap();
        assert_eq!(team["avgTeammateDistance"], 2500.0);
    }
}
