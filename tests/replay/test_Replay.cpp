#include <gtest/gtest.h>
#include "ReplayDriver.hpp"
#include "network/telemetry/TelemetryRecorder.hpp"
#include "utils/Env.hpp"
#include "core/state/SessionAggregate.hpp"
#include "core/state/LiveMatchSnapshot.hpp"
#include "database/repository/SessionRepository.hpp"
#include "database/sqlite/Statement.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>
#include <thread>

namespace omnistats::replay {
    namespace {

        std::filesystem::path FindFixturesDirectory() {
#ifdef OMNISTATS_SOURCE_DIR
            const std::filesystem::path sourceRoot(OMNISTATS_SOURCE_DIR);
            const auto candidate = sourceRoot / "tests" / "fixtures" / "replay";
            if (std::filesystem::exists(candidate)) {
                return candidate;
            }
#endif
            std::filesystem::path cur = std::filesystem::current_path();
            for (int i = 0; i < 5; ++i) {
                const auto curCandidate = cur / "tests" / "fixtures" / "replay";
                if (std::filesystem::exists(curCandidate)) {
                    return curCandidate;
                }
                if (!cur.has_parent_path() || cur.parent_path() == cur) break;
                cur = cur.parent_path();
            }
            return std::filesystem::path("tests") / "fixtures" / "replay";
        }

        bool IsUpdateGoldensEnabled() {
            const auto envVal = Env::Get("OMNISTATS_UPDATE_GOLDENS");
            return envVal.has_value() && (*envVal == "1" || *envVal == "true" || *envVal == "TRUE");
        }

        std::string ReadFileContent(const std::filesystem::path& path) {
            std::ifstream is(path, std::ios::in | std::ios::binary);
            if (!is.is_open()) return {};
            std::ostringstream ss;
            ss << is.rdbuf();
            std::string content = ss.str();
            content.erase(std::remove(content.begin(), content.end(), '\r'), content.end());
            return content;
        }

        void WriteFileContent(const std::filesystem::path& path, const std::string& content) {
            std::error_code ec;
            if (path.has_parent_path()) {
                std::filesystem::create_directories(path.parent_path(), ec);
            }
            std::ofstream os(path, std::ios::out | std::ios::trunc | std::ios::binary);
            os << content;
        }

        std::string CreateReadableDiff(const std::string& expected, const std::string& actual) {
            std::istringstream expStream(expected);
            std::istringstream actStream(actual);
            std::vector<std::string> expLines;
            std::vector<std::string> actLines;
            std::string line;
            while (std::getline(expStream, line))
                expLines.push_back(line);
            while (std::getline(actStream, line))
                actLines.push_back(line);

            std::ostringstream diff;
            diff << "\n--- Expected Golden\n+++ Actual Output\n";
            const size_t maxLines = std::max(expLines.size(), actLines.size());
            int mismatches = 0;
            for (size_t i = 0; i < maxLines && mismatches < 5; ++i) {
                const std::string& exp = (i < expLines.size()) ? expLines[i] : "<EOF>";
                const std::string& act = (i < actLines.size()) ? actLines[i] : "<EOF>";
                if (exp != act) {
                    mismatches++;
                    diff << "@@ Line " << (i + 1) << " @@\n";
                    diff << "- " << exp << "\n";
                    diff << "+ " << act << "\n";
                }
            }
            return diff.str();
        }

        void RunAndVerifyFixture(const std::string& fixtureFilename) {
            const auto fixtureDir = FindFixturesDirectory();
            std::filesystem::path fixturePath = fixtureDir / fixtureFilename;
            if (!std::filesystem::exists(fixturePath)) {
                if (fixturePath.extension() == ".log") {
                    auto alt = fixturePath;
                    alt.replace_extension(".wire");
                    if (std::filesystem::exists(alt)) fixturePath = alt;
                } else if (fixturePath.extension() == ".wire") {
                    auto alt = fixturePath;
                    alt.replace_extension(".log");
                    if (std::filesystem::exists(alt)) fixturePath = alt;
                }
            }

            ASSERT_TRUE(std::filesystem::exists(fixturePath)) << "Fixture file not found: " << fixturePath.string();

            const auto goldenPath = fixtureDir / (fixturePath.stem().string() + ".golden.json");

            ReplayDriver driver;
            const auto result = driver.ReplayFile(fixturePath);
            ASSERT_TRUE(result.success) << "Replay execution failed for " << fixtureFilename << ": " << result.errorMessage;

            std::string normalizedActual = result.goldenJson;
            normalizedActual.erase(std::remove(normalizedActual.begin(), normalizedActual.end(), '\r'), normalizedActual.end());

            if (IsUpdateGoldensEnabled()) {
                std::cout << "[ReplayTest] Writing golden file: " << goldenPath.string() << "\n";
                WriteFileContent(goldenPath, normalizedActual);
                return;
            }

            if (!std::filesystem::exists(goldenPath)) {
                FAIL() << "Golden file does not exist: " << goldenPath.string()
                       << "\nGenerate golden files by running the test suite with OMNISTATS_UPDATE_GOLDENS=1.";
            }

            const std::string expectedGolden = ReadFileContent(goldenPath);
            EXPECT_EQ(normalizedActual, expectedGolden)
                << "Golden mismatch for " << fixtureFilename << " at " << goldenPath.string()
                << CreateReadableDiff(expectedGolden, normalizedActual);
        }

    } // namespace

    TEST(ReplayHarness, Ranked2v2Win) {
        RunAndVerifyFixture("01_ranked_2v2_win.wire");
    }

    TEST(ReplayHarness, Ranked2v2Loss) {
        RunAndVerifyFixture("02_ranked_2v2_loss.wire");
    }

    TEST(ReplayHarness, Ranked2v2Overtime) {
        RunAndVerifyFixture("03_ranked_2v2_overtime.wire");
    }

    TEST(ReplayHarness, DelayedCorePreservesRecordedTimes) {
        using namespace std::chrono_literals;
        const auto path = FindFixturesDirectory() / "03_ranked_2v2_overtime.wire";
        auto records = ReadRecording(path);
        ASSERT_GE(records.size(), 4u);
        auto regulation = nlohmann::json::parse(records[1].line);
        regulation["Data"]["Game"]["TimeSeconds"] = 300;
        records.insert(records.begin() + 3, TelemetryRecord{1250, regulation.dump()});
        const auto immediate = ReplayDriver().ReplayRecords(records);
        const auto delayed = ReplayDriver({.beforeProcess = [] { std::this_thread::sleep_for(5ms); }}).ReplayRecords(records);
        ASSERT_TRUE(immediate.success) << immediate.errorMessage;
        ASSERT_TRUE(delayed.success) << delayed.errorMessage;
        EXPECT_EQ(immediate.savedMatchEndTimes, (std::vector<int64_t>{1700000001500}));
        EXPECT_EQ(delayed.savedMatchEndTimes, immediate.savedMatchEndTimes);
        ASSERT_FALSE(immediate.observedEventTimes.empty());
        EXPECT_EQ(delayed.observedEventTimes, immediate.observedEventTimes);
        ASSERT_EQ(immediate.savedDurations.size(), 1u);
        EXPECT_NEAR(immediate.savedDurations[0][0], 300.2, 0.001);
        EXPECT_NEAR(immediate.savedDurations[0][1], 0.2, 0.001);
        EXPECT_EQ(delayed.savedDurations, immediate.savedDurations);
        EXPECT_EQ(delayed.goldenObj, immediate.goldenObj);
    }

    TEST(ReplayHarness, Ranked2v2Forfeit) {
        RunAndVerifyFixture("04_ranked_2v2_forfeit.wire");
    }

    TEST(ReplayHarness, PlayerLeavesMidMatch) {
        RunAndVerifyFixture("05_player_leaves_mid_match.wire");
    }

    TEST(ReplayHarness, LocalPlayerDisconnectReconnect) {
        RunAndVerifyFixture("06_local_disconnect_reconnect.wire");
    }

    TEST(ReplayHarness, DestroyedAbandonedCompetitive) {
        RunAndVerifyFixture("07_destroyed_abandoned_competitive.wire");
    }

    TEST(ReplayHarness, CasualNonRecordable) {
        RunAndVerifyFixture("08_casual_non_recordable.wire");
    }

    TEST(ReplayHarness, ReplaySpectatorSegments) {
        RunAndVerifyFixture("09_replay_spectator.wire");
    }

    TEST(ReplayHarness, TwoConsecutiveMatches) {
        RunAndVerifyFixture("10_two_consecutive_matches.wire");
    }

    TEST(ReplayHarness, SessionResetByInactivity) {
        RunAndVerifyFixture("11_session_reset_inactivity.wire");
    }

    TEST(ReplayHarness, RankResultAfterNextMatchStarts) {
        RunAndVerifyFixture("12_rank_result_after_next_match_starts.wire");
    }

    TEST(ReplayHarness, RankResultFromPreviousSession) {
        RunAndVerifyFixture("13_rank_result_from_previous_session.wire");
    }

    TEST(ReplayHarness, RankResultDuplicate) {
        RunAndVerifyFixture("14_rank_result_duplicate.wire");
    }

    TEST(ReplayHarness, RankResultConfirmsDestroyedTie) {
        RunAndVerifyFixture("15_rank_result_confirms_destroyed_tie.wire");
    }

    TEST(ReplayHarness, RankResultCoversTwoMatches) {
        RunAndVerifyFixture("16_rank_result_covers_two_matches.wire");
    }

    TEST(ReplayHarness, RankResultConflict) {
        RunAndVerifyFixture("17_rank_result_conflict.wire");
    }

    TEST(ReplayHarness, AllDiscoveredFixtures) {
        const auto fixtureDir = FindFixturesDirectory();
        ASSERT_TRUE(std::filesystem::exists(fixtureDir)) << "Fixture dir not found: " << fixtureDir.string();

        std::vector<std::string> fixtures;
        for (const auto& entry : std::filesystem::directory_iterator(fixtureDir)) {
            if (entry.is_regular_file() && (entry.path().extension() == ".wire" || entry.path().extension() == ".log")) {
                fixtures.push_back(entry.path().filename().string());
            }
        }
        std::sort(fixtures.begin(), fixtures.end());
        ASSERT_GE(fixtures.size(), 17u);

        for (const auto& f : fixtures) {
            RunAndVerifyFixture(f);
        }
    }

    TEST(ReplayHarness, OrdinaryBackfillParityAllFixtures) {
        const auto verify = [](sqlite3* raw, const LiveMatchSnapshot& snapshot) {
            database::sqlite::Connection db(raw, false);
            using Repo = database::repository::SessionRepository;
            const auto check = [&](const SessionTotals& live, const std::string& account, const std::vector<std::string>& guids) {
                if (live.wins + live.losses == 0) return;
                database::sqlite::Statement create(db, "INSERT INTO Sessions (account, source) VALUES (?1, 'backfill');");
                create.Bind(1, account);
                create.Execute();
                const auto sessionId = db.LastInsertRowId();
                database::sqlite::Statement link(db, "UPDATE Matches SET session_id = ?1 WHERE match_guid = ?2 AND COALESCE(result_pending,0) = 0;");
                for (const auto& guid : guids) {
                    link.Reset();
                    link.Bind(1, sessionId);
                    link.Bind(2, guid);
                    link.Execute();
                }
                ASSERT_TRUE(Repo::RecomputeBackfillSession(db, sessionId, account));
                const auto actual = Repo::GetSession(db, sessionId);
                ASSERT_EQ(actual.Games(), live.wins + live.losses);
                const std::set<std::string, std::less<>> alwaysUnknown{"savesTotal", "shotsTotal", "demosTotal", "assistsTotal", "crossbarsTotal", "ownGoals", "maxGoalSpeed", "maxBallSpeed", "maxImpactForce", "fastestGoalTime"};
                ForEachOrdinaryField([&](const char* name, auto, auto output, OrdinaryFoldKind) {
                    SCOPED_TRACE(name);
                    if (alwaysUnknown.contains(name)) {
                        EXPECT_FALSE(actual.HasKnownOrdinary(name));
                    } else if (actual.HasKnownOrdinary(name)) {
                        EXPECT_EQ(actual.totals.*output, live.*output);
                    } else {
                        ADD_FAILURE() << "Expected a known reconstructable field";
                    }
                });
            };
            if (snapshot.lastSessionRecap.valid)
                check(snapshot.lastSessionRecap.totals, snapshot.lastSessionRecap.account, snapshot.lastSessionRecap.matchGuids);
            check(snapshot.sessionTotals, snapshot.myPrimaryId, snapshot.sessionMatchGuids);
        };
        size_t count = 0;
        for (const auto& entry : std::filesystem::directory_iterator(FindFixturesDirectory())) {
            if (entry.path().extension() != ".wire" && entry.path().extension() != ".log") continue;
            SCOPED_TRACE(entry.path().filename().string());
            ReplayDriver driver({.verifyOrdinary = verify});
            ASSERT_TRUE(driver.ReplayFile(entry.path()).success);
            ++count;
        }
        EXPECT_GE(count, 17u);
    }

    TEST(TelemetryRecorder, RecordAndReadBack) {
        const auto tempDir = std::filesystem::temp_directory_path() /
                             ("omnistats_rec_test_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::error_code ec;
        std::filesystem::create_directories(tempDir, ec);
        const auto logPath = tempDir / "test_recording.log";

        const std::string line1 = R"({"Event":"MatchCreated","Data":{"MatchGuid":"rec-guid-1"}})";
        const std::string line2 = R"({"Event":"RoundStarted","Data":{}})";
        const std::string line3 = R"({"Event":"MatchEnded","Data":{"WinnerTeamNum":0}})";

        {
            TelemetryRecorder recorder(logPath);
            recorder.Record(line1);
            recorder.Record(line2);
            recorder.Record(line3);

            // Test failure resilience (invalid path must not crash)
            TelemetryRecorder invalidRecorder("");
            EXPECT_NO_THROW(invalidRecorder.Record("{\"Event\":\"Dummy\"}"));
        }

        const auto records = ReadRecording(logPath);
        ASSERT_EQ(records.size(), 3u);

        EXPECT_GT(records[0].timestampMs, 0);
        EXPECT_GE(records[1].timestampMs, records[0].timestampMs);
        EXPECT_GE(records[2].timestampMs, records[1].timestampMs);

        EXPECT_EQ(records[0].line, line1);
        EXPECT_EQ(records[1].line, line2);
        EXPECT_EQ(records[2].line, line3);

        std::filesystem::remove_all(tempDir, ec);
    }

} // namespace omnistats::replay
