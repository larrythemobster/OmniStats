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
                    .map(|p| {
                        let sum = |key: &str| p[key].as_array().map_or(0, |a| a.iter().filter_map(|n| n.as_u64()).sum::<u64>());
                        format!(
                            "t{} {}/{} steals {}/{} mapped {}",
                            p["team"], p["big"], p["small"], p["stolen_big"], p["stolen_small"], sum("pad_taken")
                        )
                    })
                    .collect();
                let pads = v["pads"].as_array().map_or(0, Vec::len);
                println!("{} ms guid:{} pads:{pads} {:?}", started.elapsed().as_millis(), !v["match_guid"].as_str().unwrap_or("").is_empty(), players);
            }
            Err(e) => println!("error {e}"),
        }
    }
}
