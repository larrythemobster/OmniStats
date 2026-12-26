fn main() {
    for path in std::env::args().skip(1) {
        let bytes = std::fs::read(&path).expect("read replay");
        let started = std::time::Instant::now();
        match omnistats_replay_analysis::analyze(&bytes) {
            Ok(v) => {
                let pads = v["pads"].as_array().map_or(0, Vec::len);
                println!("{} ms guid:{} pads:{pads}", started.elapsed().as_millis(), !v["match_guid"].as_str().unwrap_or("").is_empty());
                for player in v["players"].as_array().unwrap() {
                    let mapped: u64 = player["pad_taken"].as_array().unwrap().iter().filter_map(|n| n.as_u64()).sum();
                    print!("  t{} {}/{} steals {}/{} mapped {mapped}",
                        player["team"], player["big"], player["small"], player["stolen_big"], player["stolen_small"]);
                    if let Some(plays) = player["plays"].as_object() {
                        for (key, value) in plays {
                            if let Some(events) = value.as_array() {
                                print!(" {key}:{}", events.len());
                            } else {
                                print!(" {key}:{value}");
                            }
                        }
                    }
                    println!();
                }
            }
            Err(_) => println!("analysis failed"),
        }
    }
}
