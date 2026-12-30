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
    inferred: u32,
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

fn nearest_pad(pads: &[Pad], x: f32, y: f32, kind: BoostPickupPadType) -> Option<usize> {
    let mut best = None;
    let mut distance = f32::INFINITY;
    for (i, pad) in pads.iter().enumerate() {
        if kind != BoostPickupPadType::Ambiguous && pad.big != (kind == BoostPickupPadType::Big) {
            continue;
        }
        let d = pad.distance(x, y);
        if d > SNAP_MAX_DISTANCE {
            continue;
        }
        if d < distance {
            best = Some(i);
            distance = d;
        } else if d == distance {
            best = None;
        }
    }
    best
}

impl Totals {
    fn record(&mut self, pads: &[Pad], position: Option<[f32; 3]>, kind: BoostPickupPadType,
              detection: BoostPickupDetection, steal: bool) {
        let pad = position.and_then(|[x, y, _]| nearest_pad(pads, x, y, kind));
        let inferred = detection == BoostPickupDetection::InferredOnly || kind == BoostPickupPadType::Ambiguous;
        // An unlocated boost jump cannot establish that a pad was collected or which size it was.
        if inferred && pad.is_none() {
            return;
        }
        let big = pad.map_or(kind == BoostPickupPadType::Big, |i| pads[i].big);
        self.inferred += u32::from(inferred);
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

#[derive(Clone, Copy, PartialEq)]
enum Attempt {
    Touch,
    Whiff,
    Disrupted,
}

#[derive(Clone, Copy)]
struct Commit<'a> {
    player: &'a RemoteId,
    blue: bool,
    time: f32,
    frame: usize,
    kind: Attempt,
}

#[derive(Default)]
struct CommitCount {
    plays: Vec<(usize, &'static str, bool)>,
    last: f32,
    whiffs: usize,
    standalone: Vec<usize>,
}

impl CommitCount {
    fn add(&mut self, miss: &Commit<'_>, role: &'static str, whiff: bool) {
        if let Some(play) = self.plays.last_mut().filter(|_| miss.time - self.last <= COMMIT_MERGE_SECONDS) {
            if role == "commit_touched" || play.1 == "commit_both_missed" {
                play.1 = role;
            }
            play.2 |= whiff;
        } else {
            self.plays.push((miss.frame, role, whiff));
        }
        self.last = self.last.max(miss.time);
    }

    fn write(&self, result: &mut Value, moments: &mut Vec<Value>, timeline: &Timeline) {
        result["doubleCommits"] = json!(self.plays.len());
        result["whiffs"] = json!(self.whiffs);
        for &(frame, role, whiff) in &self.plays {
            let mut play = json!({"k": role});
            if whiff {
                play["whiff"] = json!(true);
            }
            moments.push(timeline.mark(frame, play));
        }
        moments.extend(self.standalone.iter().map(|&frame| timeline.mark(frame, json!({"k": "whiff"}))));
    }
}

type TeamCommits<'a> = HashMap<&'a RemoteId, CommitCount>;

fn double_commits<'a>(
    mut events: Vec<Commit<'a>>,
    is_kickoff: impl Fn(f32) -> bool,
) -> TeamCommits<'a> {
    events.sort_unstable_by(|a, b| a.time.total_cmp(&b.time).then(a.frame.cmp(&b.frame)));
    let nearby = |time: f32| {
        let start = events.partition_point(|e| e.time < time - COMMIT_WINDOW_SECONDS);
        let end = events.partition_point(|e| e.time <= time + COMMIT_WINDOW_SECONDS);
        &events[start..end]
    };
    // Reject a contradicted miss as both an anchor and a partner.
    let valid = |miss: &Commit<'_>| !nearby(miss.time).iter().any(|e| e.kind == Attempt::Touch && e.player == miss.player);
    let mut counts = TeamCommits::new();
    for miss in events.iter().filter(|e| e.kind != Attempt::Touch && valid(e)) {
        let whiff = miss.kind == Attempt::Whiff;
        if whiff {
            counts.entry(miss.player).or_default().whiffs += 1;
        }
        let mut paired = false;
        if !is_kickoff(miss.time) {
            for other in nearby(miss.time) {
                if miss.blue != other.blue || miss.player == other.player || is_kickoff(other.time) {
                    continue;
                }
                if other.kind == Attempt::Touch {
                    counts.entry(miss.player).or_default().add(miss, "commit_missed", whiff);
                    counts.entry(other.player).or_default().add(miss, "commit_touched", false);
                } else if valid(other) {
                    let first = if other.time < miss.time { other } else { miss };
                    counts.entry(miss.player).or_default().add(first, "commit_both_missed", whiff);
                } else {
                    continue;
                }
                paired = true;
            }
        }
        if whiff && !paired {
            counts.entry(miss.player).or_default().standalone.push(miss.frame);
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
        .map(|e| Commit {
            player: &e.player, blue: e.is_team_0, time: e.time, frame: e.frame,
            kind: if e.kind == WhiffEventKind::Whiff { Attempt::Whiff } else { Attempt::Disrupted },
        }));
    events.extend(touches.iter().map(|e| Commit {
        player: &e.player, blue: e.is_team_0, time: e.time, frame: e.frame, kind: Attempt::Touch,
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
    time: f32, ball: GoalContextPosition, players: &[GoalPlayerContext], id: &RemoteId, blue: bool, team_size: usize,
) -> Option<Value> {
    let defender = players.iter().find(|p| &p.player == id && p.is_team_0 == blue)?;
    let position = defender.position?;
    let ahead = |p: GoalContextPosition| if blue { p.y > ball.y } else { p.y < ball.y };
    let mut known = 0;
    let mut team_ahead = true;
    for teammate in players.iter().filter(|p| p.is_team_0 == blue) {
        if let Some(pos) = teammate.position {
            known += 1;
            team_ahead &= ahead(pos);
        }
    }
    let mut result = json!({
        "t": time, "x": position.x.round() as i32, "y": position.y.round() as i32,
        "ballX": ball.x.round() as i32, "ballY": ball.y.round() as i32,
        "aheadOfBall": ahead(position),
    });
    if known == team_size {
        result["lastBack"] = json!(defender.is_most_back);
        result["teamAhead"] = json!(team_ahead);
    }
    if let Some(amount) = defender.boost_amount {
        result["boost"] = json!(boost_amount_to_percent(amount).clamp(0.0, 100.0).round() as u8);
    }
    Some(result)
}

fn goal_against(goal: &GoalContextEvent, id: &RemoteId, blue: bool, team_size: usize, timeline: &Timeline) -> Option<Value> {
    if goal.scoring_team_is_team_0 == blue {
        return None;
    }
    let snapshot = |time, frame, ball: Option<GoalContextPosition>, players: &[GoalPlayerContext], at_goal| {
        let mut data = defender_snapshot(time, ball?, players, id, blue, team_size)?;
        data["atGoal"] = json!(at_goal);
        Some(timeline.mark(frame, data))
    };
    goal.scorer_last_touch.as_ref().and_then(|shot| {
        snapshot(shot.time, shot.frame, shot.ball_position, &shot.players, false)
    }).or_else(|| snapshot(goal.time, goal.frame, goal.ball_position, &goal.players, true))
}

fn plays(graph: &AnalysisGraph, id: &RemoteId, blue: bool, team_size: usize, position: &PositioningStats,
         commits: Option<&TeamCommits<'_>>, timeline: &Timeline) -> Value {
    let mut result = json!({});
    let mut moments = Vec::new();
    if let Some(counts) = commits.filter(|_| position.tracked_time > position.time_no_teammates) {
        counts.get(id).unwrap_or(&CommitCount::default()).write(&mut result, &mut moments, timeline);
    } else if let Some(calc) = graph.state::<WhiffCalculator>() {
        moments.extend(calc.events().iter().filter(|e| &e.player == id && e.kind == WhiffEventKind::Whiff)
            .map(|e| timeline.mark(e.frame, json!({"k": "whiff"}))));
        result["whiffs"] = json!(moments.len());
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
        result["goalsAgainst"] = calc.goal_context_events().iter().filter_map(|g| goal_against(g, id, blue, team_size, timeline)).collect();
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
            "pad_taken": t.pad_taken, "inferred": t.inferred,
        });
        if let Some(position) = positioning_stats.get(&p.remote_id) {
            let rotation = projection.rotation.player_stats().get(&p.remote_id);
            if let Some(data) = positioning(position, rotation) {
                let team_size = if team == 0 { meta.team_zero.len() } else { meta.team_one.len() };
                player["plays"] = plays(graph, &p.remote_id, team == 0, team_size, position, commits.as_ref(), &timeline);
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
        assert_eq!(counts.inferred, 1);
    }

    #[test]
    fn boost_ambiguous_jumps_need_a_unique_pad_and_are_never_reported_as_exact() {
        let pads = [Pad { x: 0.0, y: 0.0, big: false }, Pad { x: 1000.0, y: 0.0, big: true }];
        let mut counts = Totals { pad_taken: vec![0, 0], ..Totals::default() };
        for x in [500.0, 990.0, 9000.0] {
            counts.record(&pads, Some([x, 0.0, 0.0]), BoostPickupPadType::Ambiguous, BoostPickupDetection::InferredOnly, false);
        }
        assert_eq!((counts.big, counts.small, counts.inferred), (1, 0, 1));
        assert_eq!(counts.pad_taken, [0, 1]);
    }

    #[test]
    fn double_commit_credits_both_players_once_per_play() {
        let a = RemoteId::Steam(1);
        let b = RemoteId::Steam(2);
        let miss = Commit { player: &a, blue: true, time: 10.0, frame: 100, kind: Attempt::Whiff };
        let touch = Commit { player: &b, time: 10.2, frame: 102, kind: Attempt::Touch, ..miss };
        let events = vec![
            touch, miss, Commit { time: 10.3, ..touch },
            Commit { time: 15.0, frame: 150, ..miss }, Commit { player: &b, time: 14.8, frame: 148, ..miss },
        ];
        let counts = double_commits(events, |_| false);
        assert_eq!(counts[&a].plays, [(100, "commit_missed", true), (148, "commit_both_missed", true)]);
        assert_eq!(counts[&b].plays, [(100, "commit_touched", false), (148, "commit_both_missed", true)]);
    }

    #[test]
    fn double_commit_rejects_contradicted_partner_and_merges_only_the_paired_whiff() {
        let a = RemoteId::Steam(1);
        let b = RemoteId::Steam(2);
        let miss = Commit { player: &a, blue: true, time: 10.0, frame: 100, kind: Attempt::Whiff };
        let partner = Commit { player: &b, time: 9.8, frame: 98, ..miss };
        let touch = Commit { time: 9.9, frame: 99, kind: Attempt::Touch, ..partner };
        let later = Commit { time: 15.0, frame: 150, ..miss };
        for events in [vec![partner, touch, miss, later], vec![later, miss, touch, partner]] {
            let counts = double_commits(events, |_| false);
            assert_eq!(counts[&b].plays, [(100, "commit_touched", false)]);
            assert_eq!(counts[&b].whiffs, 0);
            let mut result = json!({});
            let mut moments = vec![];
            let timeline = Timeline((0..200).map(|i| (i as f32, 300 - i, false)).collect());
            counts[&a].write(&mut result, &mut moments, &timeline);
            assert_eq!(result, json!({"doubleCommits":1,"whiffs":2}));
            assert_eq!(moments, [
                json!({"k":"commit_missed","whiff":true,"f":96,"c":200}),
                json!({"k":"whiff","f":146,"c":150}),
            ]);
        }
        // The touch can disprove the partner miss even outside the anchor's window.
        let counts = double_commits(vec![partner, Commit { time: 9.4, ..touch }, miss], |_| false);
        assert_eq!(counts[&a].standalone, [100]);
        assert!(counts[&a].plays.is_empty());
    }

    #[test]
    fn double_commit_prefers_a_teammate_touch_over_another_teammates_miss() {
        let a = RemoteId::Steam(1);
        let b = RemoteId::Steam(2);
        let c = RemoteId::Steam(3);
        let miss = Commit { player: &a, blue: true, time: 10.0, frame: 100, kind: Attempt::Disrupted };
        let other = Commit { player: &b, time: 10.1, frame: 101, ..miss };
        let touch = Commit { player: &c, time: 10.2, frame: 102, kind: Attempt::Touch, ..miss };
        let counts = double_commits(vec![miss, other, touch], |_| false);
        assert_eq!(counts[&a].plays, [(100, "commit_missed", false)]);
        assert_eq!(counts[&b].plays, [(100, "commit_missed", false)]);
        assert_eq!(counts[&c].plays, [(100, "commit_touched", false)]);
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
        let miss = Commit { player: &a, blue: true, time: 10.0, frame: 0, kind: Attempt::Disrupted };
        let touch = Commit { player: &b, time: 10.2, kind: Attempt::Touch, ..miss };
        let pass = Commit { time: 9.95, kind: Attempt::Touch, ..miss };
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
        let solo = plays(&graph, &id, true, 1, &p, Some(&counts), &timeline);
        assert!(solo.get("doubleCommits").is_none());
        p.time_no_teammates = 0.0;
        let team = plays(&graph, &id, true, 2, &p, Some(&counts), &timeline);
        assert_eq!(team["doubleCommits"], 0);
        assert_eq!(team["whiffs"], 0);
        let missing = plays(&graph, &id, true, 2, &p, None, &timeline);
        assert!(missing.get("whiffs").is_none());
        assert!(missing.get("doubleCommits").is_none());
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
                defender_snapshot(1.0, ball, ps, &RemoteId::Steam(id), blue, 2).unwrap()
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
            for ps in [&players[..], &players[..1]] {
                let missing = snapshot(ps, 1);
                assert!(missing.get("teamAhead").is_none());
                assert!(missing.get("lastBack").is_none());
                assert_eq!(missing["aheadOfBall"], true);
            }
        }
    }

    #[test]
    fn defenders_use_the_goal_frame_only_when_the_touch_snapshot_is_missing() {
        let id = RemoteId::Steam(1);
        let ball = GoalContextPosition::default();
        let player = GoalPlayerContext {
            player: id.clone(), is_team_0: true, position: Some(ball), boost_amount: None,
            average_boost_in_leadup: None, min_boost_in_leadup: None, is_most_back: true,
        };
        let timeline = Timeline((0..20).map(|i| (i as f32, 300 - i, false)).collect());
        let mut goal = GoalContextEvent {
            time: 12.0, frame: 12, scoring_team_is_team_0: false, scorer: None,
            scoring_team_most_back_player: None, defending_team_most_back_player: None,
            ball_position: Some(ball), ball_speed_at_goal: None, ball_air_time_before_goal: None,
            pressure_duration_before_goal: None, time_after_kickoff: None, goal_buildup: Default::default(),
            scorer_last_touch: None, players: vec![player.clone()], tags: vec![],
        };
        let snapshot = |goal: &GoalContextEvent| goal_against(goal, &id, true, 1, &timeline).unwrap();
        let fallback = snapshot(&goal);
        assert_eq!(fallback["atGoal"], true);
        assert_eq!(fallback["c"], 288);
        goal.scorer_last_touch = Some(subtr_actor::GoalTouchContext {
            touch_id: None, time: 10.0, frame: 10, player: RemoteId::Steam(2), is_team_0: false,
            ball_position: None, ball_speed_after_touch: None, player_position: None, players: vec![player],
        });
        assert_eq!(snapshot(&goal), fallback);
        goal.scorer_last_touch.as_mut().unwrap().ball_position = Some(ball);
        let shot = snapshot(&goal);
        assert_eq!(shot["atGoal"], false);
        assert_eq!(shot["c"], 290);
        assert_eq!(shot["t"], 10.0);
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
