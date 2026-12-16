// Prints per-player pad counts for each replay path, without names or IDs.
fn main() {
    for path in std::env::args().skip(1) {
        let bytes = std::fs::read(&path).expect("read replay");
        let started = std::time::Instant::now();
        match omnistats_replay_analysis::analyze(&bytes) {
            Ok(v) => {
                let players: Vec<String> = v["players"]
                    .as_array()
                    .unwrap()
                    .iter()
                    .map(|p| format!("t{} {}/{} steals {}/{}", p["team"], p["big"], p["small"], p["stolen_big"], p["stolen_small"]))
                    .collect();
                println!("{} ms guid:{} {:?}", started.elapsed().as_millis(), !v["match_guid"].as_str().unwrap_or("").is_empty(), players);
            }
            Err(e) => println!("error {e}"),
        }
    }
}
