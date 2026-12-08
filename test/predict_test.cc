//
// Copyright RIME Developers
// Distributed under the BSD License
//
#include <filesystem>
#include <fstream>
#include <sstream>
#include <vector>
#include <gtest/gtest.h>
#include <leveldb/db.h>
#include <msgpack.hpp>
#include <sqlite3.h>
#include <rime/candidate.h>
#include <rime/config.h>
#include <rime/context.h>
#include <rime/deployer.h>
#include <rime/dict/level_db.h>
#include <rime/engine.h>
#include <rime/lever/user_dict_manager.h>
#include <rime/menu.h>
#include <rime/schema.h>
#include <rime/service.h>
#include <rime/ticket.h>
#include <rime/translation.h>
#include "predictor.h"
#include "predict_defaults.h"
#include "predict_engine.h"
#include "rule_trigger_engine.h"

using namespace rime;

namespace {

class PredictContextTest : public ::testing::Test {
 protected:
  void SetUp() override {
    db_path_ =
        path(string("predict_context_") +
             ::testing::UnitTest::GetInstance()->current_test_info()->name() +
             ".userdb");
    cleaner_ = std::make_unique<ScopedDbCleaner>(db_path_);
    engine_.reset(Engine::Create());
    engine_->ApplySchema(new Schema("predict_context_test", new Config));
  }

  struct ScopedDbCleaner {
    explicit ScopedDbCleaner(path value) : value(std::move(value)) {}
    ~ScopedDbCleaner() {
      std::error_code error;
      std::filesystem::remove_all(value, error);
    }
    path value;
  };

  void Seed(const string& key, const vector<Prediction>& predictions) {
    ASSERT_FALSE(db_);
    leveldb::Options options;
    options.create_if_missing = true;
    leveldb::DB* raw = nullptr;
    ASSERT_TRUE(leveldb::DB::Open(options, db_path_.string(), &raw).ok());
    std::unique_ptr<leveldb::DB> owned(raw);
    msgpack::sbuffer buffer;
    msgpack::pack(buffer, predictions);
    ASSERT_TRUE(raw->Put(leveldb::WriteOptions(), key,
                         leveldb::Slice(buffer.data(), buffer.size()))
                    .ok());
  }

  an<PredictEngine> Open(int context = 2,
                         an<RuleTriggerEngine> rules = nullptr,
                         UserRulePriority priority = UserRulePriority::Auto,
                         int recent_seconds = 7200,
                         an<LegacyPredictDb> fallback = nullptr) {
    if (!db_) {
      db_ = New<PredictDb>(db_path_);
    }
    return New<PredictEngine>(db_, fallback, rules, 1, 5, 5, 90, true, true,
                              context, priority, recent_seconds);
  }

  an<RuleTriggerEngine> Rules() {
    auto rules = New<RuleTriggerEngine>();
    Config config;
    auto list = New<ConfigList>();
    auto rule = New<ConfigMap>();
    rule->Set("trigger", New<ConfigValue>("乙"));
    auto words = New<ConfigList>();
    words->Append(New<ConfigValue>("规则词"));
    rule->Set("candidates", words);
    list->Append(rule);
    config.SetItem("predict_trigger_rules", list);
    rules->LoadFromConfig(&config);
    return rules;
  }

  Context* History(std::initializer_list<CommitRecord> records) {
    auto* ctx = engine_->context();
    ctx->commit_history().clear();
    for (const auto& record : records) {
      ctx->commit_history().Push(record);
    }
    return ctx;
  }

  vector<string> Words(const an<PredictEngine>& engine) {
    vector<string> words;
    for (int i = 0; i < engine->num_candidates(); ++i) {
      words.push_back(engine->candidates(i));
    }
    return words;
  }

  void CommitShadow(const string& canonical,
                    const string& display,
                    bool prediction = false) {
    auto* ctx = engine_->context();
    ctx->set_input("x");
    ctx->composition().clear();
    Segment segment(0, 1);
    segment.status = Segment::kSelected;
    if (prediction) {
      segment.tags.insert("prediction");
    }
    auto genuine = New<SimpleCandidate>(prediction ? "prediction" : "phrase", 0,
                                        1, canonical);
    auto translation = New<FifoTranslation>();
    translation->Append(New<ShadowCandidate>(genuine, "simplified", display));
    segment.menu = New<Menu>();
    segment.menu->AddTranslation(translation);
    ctx->composition().push_back(segment);
    ASSERT_TRUE(ctx->Commit());
  }

  path db_path_;
  std::unique_ptr<ScopedDbCleaner> cleaner_;
  an<PredictDb> db_;
  the<Engine> engine_;
};

class CanonicalPredictorForTest : public Predictor {
 public:
  using Predictor::Predictor;
  using Predictor::PreparePredictionContext;
};

class TimedPredictorForTest : public Predictor {
 public:
  using Predictor::Predictor;
  using Predictor::PreparePredictionContext;
  void Advance(int milliseconds) {
    now_ += std::chrono::milliseconds(milliseconds);
  }

 protected:
  std::chrono::steady_clock::time_point CommitTime() const override {
    return now_;
  }

 private:
  std::chrono::steady_clock::time_point now_{};
};

class ScopedPredictPaths {
 public:
  explicit ScopedPredictPaths(const path& root)
      : deployer_(Service::instance().deployer()),
        old_user_(deployer_.user_data_dir),
        old_shared_(deployer_.shared_data_dir) {
    deployer_.user_data_dir = root / "user";
    deployer_.shared_data_dir = root / "shared";
    std::filesystem::create_directories(deployer_.user_data_dir);
    std::filesystem::create_directories(deployer_.shared_data_dir);
  }
  ~ScopedPredictPaths() {
    deployer_.user_data_dir = old_user_;
    deployer_.shared_data_dir = old_shared_;
  }

 private:
  Deployer& deployer_;
  path old_user_;
  path old_shared_;
};

class ScopedPathCleaner {
 public:
  explicit ScopedPathCleaner(path target) : target_(std::move(target)) {}
  ~ScopedPathCleaner() {
    std::error_code ec;
    std::filesystem::remove_all(target_, ec);
  }

 private:
  path target_;
};

class PredictorForTest : public Predictor {
 public:
  using Predictor::Predictor;
};

class RuleTriggerEngineForTest : public RuleTriggerEngine {
 public:
  using RuleTriggerEngine::MatchRule;

  vector<string> MatchAt(const string& query,
                         const string& scene,
                         int year,
                         int month,
                         int day) {
    std::tm date = {};
    date.tm_year = year - 1900;
    date.tm_mon = month - 1;
    date.tm_mday = day;
    date.tm_hour = 12;
    std::mktime(&date);
    auto tags = GetTodayTags(scene, date);
    vector<string> words;
    for (const auto& rule : rules_) {
      if (MatchRule(rule, query, scene, tags, date) &&
          std::find(words.begin(), words.end(), rule.candidate) == words.end())
        words.push_back(rule.candidate);
    }
    return words;
  }
};

}  // namespace

TEST_F(PredictContextTest, NewerContextualLearningCanRankFirst) {
  const uint64_t now = std::time(nullptr);
  Seed("乙", {{"单词", 1, 100, 1, now - 60}});
  Seed("__chain__:甲\n乙", {{"上下文词", 1, 1, 1, now - 10}});
  auto predict = Open();
  ASSERT_TRUE(
      predict->Predict(History({{"phrase", "甲"}, {"phrase", "乙"}}), "乙"));
  EXPECT_EQ((vector<string>{"上下文词", "单词"}), Words(predict));
}

TEST_F(PredictContextTest, NewerSingleLearningCanOvertakeContext) {
  const uint64_t now = std::time(nullptr);
  Seed("乙", {{"单词", 1, 1, 1, now - 10}});
  Seed("__chain__:甲\n乙", {{"上下文词", 1, 100, 1, now - 60}});
  auto predict = Open();
  ASSERT_TRUE(
      predict->Predict(History({{"phrase", "甲"}, {"phrase", "乙"}}), "乙"));
  EXPECT_EQ("单词", predict->candidates(0));
}

TEST_F(PredictContextTest,
       EqualSecondPrefersSpecificContextWithoutTwoSlotLimit) {
  const uint64_t now = std::time(nullptr);
  Seed("乙", {{"单词", 1, 100, 1, now}});
  Seed("__chain__:甲\n乙", {{"上下文甲", 1, 1, 1, now},
                            {"上下文乙", 1, 2, 1, now},
                            {"上下文丙", 1, 3, 1, now}});
  auto predict = Open();
  ASSERT_TRUE(
      predict->Predict(History({{"phrase", "甲"}, {"phrase", "乙"}}), "乙"));
  EXPECT_EQ("上下文丙", predict->candidates(0));
  EXPECT_EQ("单词", predict->candidates(3));
}

TEST_F(PredictContextTest, PromotionWindowIsSharedAndDoesNotExpireLearning) {
  const uint64_t now = std::time(nullptr);
  Seed("乙", {{"单词", 1, 1, 1, now - 3600}});
  Seed("__chain__:甲\n乙", {{"上下文词", 1, 1, 1, now - 3601}});
  auto* ctx = History({{"phrase", "甲"}, {"phrase", "乙"}});
  auto predict = Open(2, Rules());
  ASSERT_TRUE(predict->Predict(ctx, "乙"));
  EXPECT_EQ((vector<string>{"单词", "上下文词", "规则词"}), Words(predict));
  auto short_window = Open(2, Rules(), UserRulePriority::Auto, 1800);
  ASSERT_TRUE(short_window->Predict(ctx, "乙"));
  EXPECT_EQ((vector<string>{"规则词", "单词", "上下文词"}),
            Words(short_window));
}

TEST_F(PredictContextTest, StopsContextAtPunctuationRawAndThruBoundaries) {
  const uint64_t now = std::time(nullptr);
  Seed("乙", {{"单词", 1, 1, 1, now - 60}});
  Seed("__chain__:甲\n乙", {{"上下文词", 1, 1, 1, now}});
  auto predict = Open();
  for (const string type : {"punct", "raw", "thru"}) {
    auto* ctx = History({{"phrase", "甲"}, {type, "。"}, {"phrase", "乙"}});
    ASSERT_TRUE(predict->Predict(ctx, "乙"));
    EXPECT_EQ((vector<string>{"单词"}), Words(predict)) << type;
  }
}

TEST_F(PredictContextTest, ZeroWindowDisablesPromotionWithinCurrentSecond) {
  const uint64_t now = std::time(nullptr);
  Seed("乙", {{"单词", 1, 1, 1, now}});
  auto predict = Open(2, Rules(), UserRulePriority::Auto, 0);
  ASSERT_TRUE(predict->Predict(History({{"phrase", "乙"}}), "乙"));
  EXPECT_EQ((vector<string>{"规则词", "单词"}), Words(predict));
}

TEST_F(PredictContextTest, CanonicalHistoryPreservesSegmentGroupsAndRawTail) {
  auto predict = Open();
  CanonicalPredictorForTest predictor(Ticket(engine_.get()), predict);
  for (const auto status : {Segment::kSelected, Segment::kConfirmed}) {
    auto* ctx = History({});
    ctx->set_input("xyz");
    ctx->composition().clear();
    for (size_t i = 0; i < 2; ++i) {
      Segment segment(i, i + 1);
      segment.status = i == 0 ? status : Segment::kSelected;
      auto genuine =
          New<SimpleCandidate>("phrase", i, i + 1, i == 0 ? "我" : "们");
      auto translation = New<FifoTranslation>();
      translation->Append(
          New<ShadowCandidate>(genuine, "simplified", i == 0 ? "我" : "們"));
      segment.menu = New<Menu>();
      segment.menu->AddTranslation(translation);
      ctx->composition().push_back(segment);
    }
    ASSERT_TRUE(ctx->Commit());
    Context canonical;
    predictor.PreparePredictionContext(ctx, &canonical);
    const auto& history = canonical.commit_history();
    EXPECT_EQ(status == Segment::kConfirmed ? 3u : 2u, history.size());
    EXPECT_EQ(status == Segment::kConfirmed ? "我" : "我们",
              history.front().text);
    EXPECT_EQ("phrase", history.front().type);
    EXPECT_EQ("raw", history.back().type);
    EXPECT_EQ("z", history.back().text);
  }
}

TEST_F(PredictContextTest, ContextTwoStillLearnsAndQueriesSingleCommit) {
  auto predict = Open();
  auto* ctx = History({{"phrase", "甲"}, {"phrase", "乙"}, {"phrase", "丙"}});
  predict->UpdatePredict(ctx, "乙", "丙", false);
  vector<Prediction> records;
  ASSERT_TRUE(db_->LookupPredictions("__scene__:general|乙", &records));
  ASSERT_EQ(1u, records.size());
  EXPECT_EQ("丙", records.front().word);
  ASSERT_TRUE(
      db_->LookupPredictions("__scene__:general|__chain__:甲\n乙", &records));
  EXPECT_EQ("丙", records.front().word);
  ASSERT_TRUE(predict->Predict(History({{"phrase", "乙"}}), "乙"));
  EXPECT_EQ("丙", predict->candidates(0));
  auto single_only = Open(1);
  ASSERT_TRUE(single_only->Predict(
      History({{"phrase", "丁"}, {"phrase", "乙"}}), "乙"));
  EXPECT_EQ("丙", single_only->candidates(0));
}

TEST_F(PredictContextTest, DeletesBeforeCommitAcrossChainAndStaleScenes) {
  auto predict = Open();
  auto* ctx = History({{"phrase", "甲"}, {"phrase", "乙"}, {"phrase", "丙"}});
  ctx->set_property("client_app", "telegram");
  predict->UpdatePredict(ctx, "乙", "丙", false);
  ctx = History({{"phrase", "甲"}, {"phrase", "乙"}});
  ctx->set_property("client_app", "lark");
  predict->UpdatePredict(ctx, "乙", "丙", true);
  vector<Prediction> records;
  ASSERT_TRUE(
      db_->LookupPredictions("__scene__:office|__chain__:甲\n乙", &records));
  ASSERT_EQ(1u, records.size());
  EXPECT_LT(records.front().commits, 0);
  EXPECT_FALSE(predict->Predict(ctx, "乙"));
  ctx->set_property("client_app", "telegram");
  EXPECT_TRUE(predict->Predict(ctx, "乙"));
  EXPECT_TRUE(predict->Predict(History({{"phrase", "乙"}}), "乙"));
  ctx->set_property("client_app", "unknown-app");
  EXPECT_FALSE(predict->Predict(ctx, "乙"));
  ctx = History({{"phrase", "甲"}, {"phrase", "乙"}, {"phrase", "丙"}});
  ctx->set_property("client_app", "lark");
  predict->UpdatePredict(ctx, "乙", "丙", false);
  ASSERT_TRUE(
      predict->Predict(History({{"phrase", "甲"}, {"phrase", "乙"}}), "乙"));
  EXPECT_EQ("丙", predict->candidates(0));
}

TEST_F(PredictContextTest,
       TombstoneMasksRuleAndStaticFallbackWithoutPriorLearning) {
  const path fallback_path{db_path_.string() + ".fallback"};
  ScopedPathCleaner cleanup(fallback_path);
  predict_legacy::RawData data;
  data["乙"] = {{"静态词", 1.0}};
  LegacyPredictDb builder(fallback_path);
  ASSERT_TRUE(builder.Build(data));
  ASSERT_TRUE(builder.Save());
  builder.Close();
  auto fallback = New<LegacyPredictDb>(fallback_path);
  ASSERT_TRUE(fallback->Load());
  auto predict = Open(2, Rules(), UserRulePriority::Auto, 7200, fallback);
  auto* ctx = History({{"phrase", "乙"}});
  ctx->set_option("office_scene", true);
  predict->UpdatePredict(ctx, "乙", "规则词", true);
  predict->UpdatePredict(ctx, "乙", "静态词", true);
  EXPECT_FALSE(predict->Predict(ctx, "乙"));
  ctx->set_option("office_scene", false);
  ASSERT_TRUE(predict->Predict(ctx, "乙"));
  EXPECT_EQ((vector<string>{"规则词", "静态词"}), Words(predict));
  predict->UpdatePredict(ctx, "乙", "规则词", true);
  predict->UpdatePredict(ctx, "乙", "静态词", true);
  EXPECT_FALSE(predict->Predict(ctx, "乙"));
  predict->UpdatePredict(ctx, "乙", "规则词", false);
  ASSERT_TRUE(predict->Predict(ctx, "乙"));
  EXPECT_EQ((vector<string>{"规则词"}), Words(predict));
}

TEST_F(PredictContextTest, CanonicalHistoryKeepsBothTraditionalCommits) {
  auto predict = Open();
  CanonicalPredictorForTest processor(Ticket(engine_.get()), predict);
  CommitShadow("我们", "我們");
  CommitShadow("应该", "應該");
  CommitShadow("学习", "學習");
  auto* ctx = engine_->context();
  Context canonical;
  processor.PreparePredictionContext(ctx, &canonical);
  EXPECT_EQ("學習", ctx->commit_history().back().text);
  EXPECT_EQ("学习", canonical.commit_history().back().text);
  EXPECT_EQ("我们", canonical.commit_history().front().text);
  predict->UpdatePredict(&canonical, "应该", "学习", false);
  ctx->commit_history().clear();
  CommitShadow("我们", "我們");
  CommitShadow("应该", "應該");
  processor.PreparePredictionContext(ctx, &canonical);
  ASSERT_TRUE(predict->Predict(&canonical, "应该"));
  EXPECT_EQ("学习", predict->candidates(0));
}

TEST_F(PredictContextTest, CanonicalHistorySurvivesRolloverRawKeysAndReset) {
  auto predict = Open();
  CanonicalPredictorForTest processor(Ticket(engine_.get()), predict);
  for (int i = 0; i < 25; ++i) {
    CommitShadow("学习", "學習");
  }
  auto* ctx = engine_->context();
  ctx->commit_history().Push(CommitRecord("raw", "x"));
  Context canonical;
  processor.PreparePredictionContext(ctx, &canonical);
  ASSERT_EQ(20u, canonical.commit_history().size());
  EXPECT_EQ("学习", canonical.commit_history().front().text);
  EXPECT_EQ("raw", canonical.commit_history().back().type);
  ctx->commit_history().clear();
  CommitShadow("应该", "應該", true);
  processor.PreparePredictionContext(ctx, &canonical);
  ASSERT_EQ(1u, canonical.commit_history().size());
  EXPECT_EQ("prediction", canonical.commit_history().back().type);
  EXPECT_EQ("应该", canonical.commit_history().back().text);
  EXPECT_EQ("simplified", ctx->commit_history().back().type);
}

TEST(RimePredictTest, DeleteMarksAllDuplicateWordsUnderSameKey) {
  const path db_path{"predict_db_test.userdb"};
  const path snapshot_path{"predict_db_test.userdb.txt"};
  ScopedPathCleaner db_cleaner(db_path);
  ScopedPathCleaner snapshot_cleaner(snapshot_path);

  leveldb::Options options;
  options.create_if_missing = true;
  leveldb::DB* raw_db = nullptr;
  ASSERT_TRUE(leveldb::DB::Open(options, db_path.string(), &raw_db).ok());

  std::vector<Prediction> predict = {
      {"候选", 1.0, 3, 1.0, 101},
      {"候选", 0.6, 2, 0.6, 102},
      {"其他", 0.4, 1, 0.4, 103},
  };
  msgpack::sbuffer sbuf;
  msgpack::pack(sbuf, predict);
  ASSERT_TRUE(raw_db
                  ->Put(leveldb::WriteOptions(), "key",
                        leveldb::Slice(sbuf.data(), sbuf.size()))
                  .ok());
  delete raw_db;

  PredictDb db(db_path);
  ASSERT_TRUE(db.valid());

  db.UpdatePredict("key", "候选", true);
  ASSERT_TRUE(db.Backup(snapshot_path, 0));

  std::ifstream in(snapshot_path.string());
  ASSERT_TRUE(in.is_open());

  string line;
  int deleted_count = 0;
  while (std::getline(in, line)) {
    if (line.rfind("key\t候选\t", 0) != 0) {
      continue;
    }
    ++deleted_count;
    EXPECT_NE(line.find("c=-"), string::npos) << line;
  }
  EXPECT_EQ(1, deleted_count);
}

TEST(RimePredictTest, FallsBackToLegacyPredictDbWhenUserDbMissingKey) {
  const path user_db_path{"predict_fallback_test.userdb"};
  const path fallback_db_path{"predict_fallback_test.db"};
  ScopedPathCleaner user_db_cleaner(user_db_path);
  ScopedPathCleaner fallback_db_cleaner(fallback_db_path);

  auto user_db = std::make_shared<PredictDb>(user_db_path);
  ASSERT_TRUE(user_db->valid());

  predict_legacy::RawData fallback_data;
  fallback_data["今天"] = {
      {"天气", 2.0},
      {"不错", 1.0},
  };
  LegacyPredictDb fallback_builder(fallback_db_path);
  ASSERT_TRUE(fallback_builder.Build(fallback_data));
  ASSERT_TRUE(fallback_builder.Save());
  fallback_builder.Close();

  auto fallback_db = std::make_shared<LegacyPredictDb>(fallback_db_path);
  ASSERT_TRUE(fallback_db->Load());
  ASSERT_TRUE(fallback_db->valid());

  PredictEngine engine(user_db, fallback_db, nullptr, 0, 3, 0, 0, true, true, 2,
                       UserRulePriority::Auto);
  ASSERT_TRUE(engine.Predict(nullptr, "今天"));
  ASSERT_EQ(2, engine.num_candidates());
  EXPECT_EQ("天气", engine.candidates(0));
  EXPECT_EQ("不错", engine.candidates(1));
}

TEST(RimePredictTest, LegacyDatabaseBuildSkipsKeysWithoutCandidates) {
  const path db_path{"predict_legacy_empty_keys.db"};
  ScopedPathCleaner cleaner(db_path);
  predict_legacy::RawData data;
  data["empty-before"] = {};
  data["key"] = {{"候选", 2.0}, {"其他", 1.0}};
  data["zz-empty-after"] = {};
  LegacyPredictDb db(db_path);
  ASSERT_TRUE(db.Build(data));
  ASSERT_TRUE(db.Save());
  db.Close();
  ASSERT_TRUE(db.Load());
  vector<string> candidates;
  ASSERT_TRUE(db.Lookup("key", &candidates));
  EXPECT_EQ((vector<string>{"候选", "其他"}), candidates);
  EXPECT_FALSE(db.Lookup("empty-before", &candidates));
  EXPECT_FALSE(db.Lookup("zz-empty-after", &candidates));
}

TEST(RimePredictTest, LegacyDatabaseRejectsEmptyCandidateSets) {
  const path db_path{"predict_legacy_no_candidates.db"};
  ScopedPathCleaner cleaner(db_path);
  LegacyPredictDb db(db_path);
  EXPECT_FALSE(db.Build({}));
  db.Close();
  EXPECT_FALSE(db.Build({{"empty", {}}}));
}

TEST(RimePredictTest, PredictionDecodingPreservesFormatsAndRejectsPartialData) {
  const path db_path{"predict_decode_formats.userdb"};
  ScopedPathCleaner cleaner(db_path);
  {
    leveldb::Options options;
    options.create_if_missing = true;
    leveldb::DB* raw = nullptr;
    ASSERT_TRUE(leveldb::DB::Open(options, db_path.string(), &raw).ok());
    const std::unique_ptr<leveldb::DB> owned(raw);
    msgpack::sbuffer current;
    msgpack::pack(current, vector<Prediction>{{"当前", 2.0, 3, 1.5, 100}});
    ASSERT_TRUE(raw->Put(leveldb::WriteOptions(), "current",
                         leveldb::Slice(current.data(), current.size()))
                    .ok());
    msgpack::sbuffer legacy;
    msgpack::pack(legacy, vector<std::pair<string, double>>{{"旧版", 2.0}});
    ASSERT_TRUE(raw->Put(leveldb::WriteOptions(), "legacy",
                         leveldb::Slice(legacy.data(), legacy.size()))
                    .ok());
    const string text = string(1, '\0') + "文本\t2\n";
    ASSERT_TRUE(raw->Put(leveldb::WriteOptions(), "text", text).ok());
    msgpack::sbuffer malformed;
    msgpack::packer<msgpack::sbuffer> packer(malformed);
    packer.pack_array(2);
    packer.pack(Prediction{"不完整", 1.0, 1, 1.0, 100});
    packer.pack(42);
    ASSERT_TRUE(raw->Put(leveldb::WriteOptions(), "malformed",
                         leveldb::Slice(malformed.data(), malformed.size()))
                    .ok());
  }
  PredictDb db(db_path);
  ASSERT_TRUE(db.valid());
  vector<Prediction> predictions;
  ASSERT_TRUE(db.LookupPredictions("current", &predictions));
  ASSERT_EQ(1u, predictions.size());
  EXPECT_EQ("当前", predictions[0].word);
  EXPECT_EQ(3, predictions[0].commits);
  EXPECT_EQ(100u, predictions[0].tick);
  ASSERT_TRUE(db.LookupPredictions("legacy", &predictions));
  ASSERT_EQ(1u, predictions.size());
  EXPECT_EQ("旧版", predictions[0].word);
  EXPECT_DOUBLE_EQ(2.0, predictions[0].count);
  ASSERT_TRUE(db.LookupPredictions("text", &predictions));
  ASSERT_EQ(1u, predictions.size());
  EXPECT_EQ("文本", predictions[0].word);
  EXPECT_DOUBLE_EQ(2.0, predictions[0].count);
  EXPECT_FALSE(db.LookupPredictions("malformed", &predictions));
  EXPECT_TRUE(predictions.empty());
}

TEST(RimePredictTest, RuleDatabaseRecoversFromInvalidMetadataVersions) {
  const path db_path{"predict_invalid_versions.db"};
  ScopedPathCleaner cleaner(db_path);
  const vector<string> versions = {"", "4junk", "999999999999999999999999"};
  for (const auto& version : versions) {
    sqlite3* raw = nullptr;
    ASSERT_EQ(SQLITE_OK, sqlite3_open(db_path.string().c_str(), &raw));
    const std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw,
                                                                sqlite3_close);
    const string sql =
        "DROP TABLE IF EXISTS trigger_rules;"
        "CREATE TABLE IF NOT EXISTS meta(key TEXT PRIMARY KEY, value TEXT NOT "
        "NULL); DELETE FROM meta;"
        "INSERT INTO meta VALUES('version', '" +
        version + "'), ('holidays_version', '" + version + "');";
    ASSERT_EQ(SQLITE_OK,
              sqlite3_exec(raw, sql.c_str(), nullptr, nullptr, nullptr));
    RuleTriggerEngine rules;
    ASSERT_TRUE(rules.LoadFromDB(db_path));
    sqlite3_stmt* statement = nullptr;
    ASSERT_EQ(SQLITE_OK,
              sqlite3_prepare_v2(raw, "SELECT value FROM meta ORDER BY key", -1,
                                 &statement, nullptr));
    const std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> query(
        statement, sqlite3_finalize);
    ASSERT_EQ(SQLITE_ROW, sqlite3_step(statement));
    EXPECT_EQ(kHolidaysVersion, sqlite3_column_int(statement, 0)) << version;
    ASSERT_EQ(SQLITE_ROW, sqlite3_step(statement));
    EXPECT_EQ(kTriggerRulesVersion, sqlite3_column_int(statement, 0))
        << version;
    EXPECT_EQ(SQLITE_DONE, sqlite3_step(statement));
  }
}

TEST(RimePredictTest, BackupPrunesExpiredDeletedRecords) {
  const path db_path{"predict_prune_test.userdb"};
  const path snapshot_path{"predict_prune_test.userdb.txt"};
  ScopedPathCleaner db_cleaner(db_path);
  ScopedPathCleaner snapshot_cleaner(snapshot_path);

  leveldb::Options options;
  options.create_if_missing = true;
  leveldb::DB* raw_db = nullptr;
  ASSERT_TRUE(leveldb::DB::Open(options, db_path.string(), &raw_db).ok());

  const uint64_t now = static_cast<uint64_t>(std::time(nullptr));
  const uint64_t one_day = 24 * 3600;
  std::vector<Prediction> predict = {
      {"过期删除", 0.8, -3, 0.0, now - 120 * one_day},
      {"未过期删除", 0.6, -2, 0.0, now - 10 * one_day},
      {"正常词", 1.0, 4, 1.0, now - 120 * one_day},
  };
  msgpack::sbuffer sbuf;
  msgpack::pack(sbuf, predict);
  ASSERT_TRUE(raw_db
                  ->Put(leveldb::WriteOptions(), "key",
                        leveldb::Slice(sbuf.data(), sbuf.size()))
                  .ok());
  delete raw_db;

  PredictDb db(db_path);
  ASSERT_TRUE(db.valid());
  ASSERT_TRUE(db.Backup(snapshot_path, 90));

  std::ifstream in(snapshot_path.string());
  ASSERT_TRUE(in.is_open());

  string text((std::istreambuf_iterator<char>(in)),
              std::istreambuf_iterator<char>());
  EXPECT_EQ(text.find("\t过期删除\t"), string::npos);
  EXPECT_NE(text.find("\t未过期删除\t"), string::npos);
  EXPECT_NE(text.find("\t正常词\t"), string::npos);
}

TEST(RimePredictTest, SceneAwareLearningPromotesSceneSpecificCandidates) {
  const path db_path{"predict_scene_test.userdb"};
  ScopedPathCleaner db_cleaner(db_path);

  auto user_db = std::make_shared<PredictDb>(db_path);
  ASSERT_TRUE(user_db->valid());

  the<Engine> engine(Engine::Create());
  auto* config = new Config;
  engine->ApplySchema(new Schema("predict_scene_test", config));
  engine->context()->set_property("client_app", "lark");

  PredictEngine predict_engine(user_db, nullptr, nullptr, 0, 0, 0, 0, true,
                               true, 2, UserRulePriority::Auto);
  engine->context()->commit_history().Push(CommitRecord("phrase", "请查收"));
  engine->context()->commit_history().Push(CommitRecord("phrase", "附件"));
  predict_engine.UpdatePredict(engine->context(), "请查收", "附件", false);

  engine->context()->set_property("client_app", "telegram");
  engine->context()->commit_history().Push(CommitRecord("phrase", "请查收"));
  engine->context()->commit_history().Push(CommitRecord("phrase", "收到啦"));
  predict_engine.UpdatePredict(engine->context(), "请查收", "收到啦", false);

  engine->context()->set_property("client_app", "lark");
  ASSERT_TRUE(predict_engine.Predict(engine->context(), "请查收"));
  ASSERT_EQ("附件", predict_engine.candidates(0));

  engine->context()->set_property("client_app", "telegram");
  ASSERT_TRUE(predict_engine.Predict(engine->context(), "请查收"));
  ASSERT_EQ("收到啦", predict_engine.candidates(0));
}

TEST(RimePredictTest, RuleTriggerEngineLoadsCalendarAndSceneRules) {
  const path calendar_path{"predict_calendar_test.yaml"};
  const path rules_path{"trigger_rules_test.db"};
  ScopedPathCleaner calendar_cleaner(calendar_path);
  ScopedPathCleaner rules_cleaner(rules_path);

  std::ofstream out(calendar_path.string());
  ASSERT_TRUE(out.is_open());
  out << "solar_terms:\n";
  out << "  \"04-04\": 清明\n";
  out << "holidays:\n";
  out << "  \"2026-04-04\": [清明节]\n";
  out.close();

  RuleTriggerEngine rule_engine;
  ASSERT_TRUE(rule_engine.LoadCalendar(calendar_path));
  ASSERT_TRUE(rule_engine.LoadFromDB(rules_path));

  Config config;
  auto rules = New<ConfigList>();
  auto scene_rule = New<ConfigMap>();
  scene_rule->Set("trigger", New<ConfigValue>("请查收"));
  auto candidates = New<ConfigList>();
  candidates->Append(New<ConfigValue>("附件"));
  scene_rule->Set("candidates", candidates);
  scene_rule->Set("tag", New<ConfigValue>("scene_office"));
  rules->Append(scene_rule);
  config.SetItem("predict_trigger_rules", rules);
  rule_engine.LoadFromConfig(&config);

  auto matched = rule_engine.Match("请查收", "office");
  ASSERT_FALSE(matched.empty());
  EXPECT_EQ("附件", matched.front());
}

TEST(RimePredictTest, RecentLearningPrioritizedOverHighCommitCount) {
  const path db_path{"predict_ranking_recent_test.userdb"};
  ScopedPathCleaner db_cleaner(db_path);

  leveldb::Options options;
  options.create_if_missing = true;
  leveldb::DB* raw_db = nullptr;
  ASSERT_TRUE(leveldb::DB::Open(options, db_path.string(), &raw_db).ok());

  const uint64_t now = static_cast<uint64_t>(std::time(nullptr));
  const uint64_t one_minute = 60;

  // Both candidates within 30-min window, but different recency and commits
  std::vector<Prediction> predict = {
      {"旧候选", 1.0, 10, 1.0, now - 25 * one_minute},  // Older, more commits
      {"新候选", 1.0, 3, 1.0, now - 5 * one_minute},    // Newer, fewer commits
  };
  msgpack::sbuffer sbuf;
  msgpack::pack(sbuf, predict);
  ASSERT_TRUE(raw_db
                  ->Put(leveldb::WriteOptions(), "测试",
                        leveldb::Slice(sbuf.data(), sbuf.size()))
                  .ok());
  delete raw_db;

  auto user_db = std::make_shared<PredictDb>(db_path);
  ASSERT_TRUE(user_db->valid());

  PredictEngine engine(user_db, nullptr, nullptr, 0, 3, 0, 0, false, true, 2,
                       UserRulePriority::Auto);
  ASSERT_TRUE(engine.Predict(nullptr, "测试"));
  ASSERT_GE(engine.num_candidates(), 1);
  // Recent candidate should rank first despite fewer commits
  EXPECT_EQ("新候选", engine.candidates(0));
}

TEST(RimePredictTest, ContextualCandidatesRankedByRecency) {
  const path db_path{"predict_ranking_contextual_test.userdb"};
  ScopedPathCleaner db_cleaner(db_path);

  leveldb::Options options;
  options.create_if_missing = true;
  leveldb::DB* raw_db = nullptr;
  ASSERT_TRUE(leveldb::DB::Open(options, db_path.string(), &raw_db).ok());

  const uint64_t now = static_cast<uint64_t>(std::time(nullptr));

  // Contextual candidates within 2-hour window (requires chain key with 2
  // items)
  std::vector<Prediction> contextual_predict = {
      {"旧上下文", 1.0, 8, 1.0, now - 90 * 60},  // Older, more commits
      {"新上下文", 1.0, 2, 1.0, now - 30 * 60},  // Newer, fewer commits
  };
  msgpack::sbuffer contextual_buf;
  msgpack::pack(contextual_buf, contextual_predict);
  // Chain key format: __chain__:item1\nitem2 (requires at least 2 commit
  // history items)
  ASSERT_TRUE(
      raw_db
          ->Put(leveldb::WriteOptions(), "__chain__:甲\n乙",
                leveldb::Slice(contextual_buf.data(), contextual_buf.size()))
          .ok());
  delete raw_db;

  auto user_db = std::make_shared<PredictDb>(db_path);
  ASSERT_TRUE(user_db->valid());

  the<Engine> engine_ctx(Engine::Create());
  auto* config = new Config;
  engine_ctx->ApplySchema(new Schema("contextual_test", config));
  // Push two commit history items to match the chain key
  engine_ctx->context()->commit_history().Push(CommitRecord("phrase", "甲"));
  engine_ctx->context()->commit_history().Push(CommitRecord("phrase", "乙"));

  PredictEngine engine(user_db, nullptr, nullptr, 0, 5, 0, 0, false, true, 2,
                       UserRulePriority::Auto);
  ASSERT_TRUE(engine.Predict(engine_ctx->context(), "查询"));
  ASSERT_GE(engine.num_candidates(), 2);

  // Find positions of contextual candidates
  int new_pos = -1;
  int old_pos = -1;
  for (int i = 0; i < engine.num_candidates(); ++i) {
    if (engine.candidates(i) == "新上下文")
      new_pos = i;
    if (engine.candidates(i) == "旧上下文")
      old_pos = i;
  }

  // Recent contextual candidate should rank before older one
  ASSERT_NE(new_pos, -1) << "新上下文 not found in candidates";
  ASSERT_NE(old_pos, -1) << "旧上下文 not found in candidates";
  EXPECT_LT(new_pos, old_pos) << "新上下文 should rank before 旧上下文";
}

TEST(RimePredictTest, RuleCandidatesPromotedWhenNoRecentLearning) {
  const path db_path{"predict_ranking_rule_test.userdb"};
  ScopedPathCleaner db_cleaner(db_path);

  leveldb::Options options;
  options.create_if_missing = true;
  leveldb::DB* raw_db = nullptr;
  ASSERT_TRUE(leveldb::DB::Open(options, db_path.string(), &raw_db).ok());

  const uint64_t now = static_cast<uint64_t>(std::time(nullptr));
  const uint64_t one_hour = 3600;

  // All learning candidates outside both time windows (30-min and 2-hour)
  std::vector<Prediction> predict = {
      {"旧学习", 1.0, 5, 1.0, now - 3 * one_hour},
  };
  msgpack::sbuffer sbuf;
  msgpack::pack(sbuf, predict);
  ASSERT_TRUE(raw_db
                  ->Put(leveldb::WriteOptions(), "触发",
                        leveldb::Slice(sbuf.data(), sbuf.size()))
                  .ok());
  delete raw_db;

  auto user_db = std::make_shared<PredictDb>(db_path);
  ASSERT_TRUE(user_db->valid());

  // Create rule engine with a matching rule
  auto rule_engine = std::make_shared<RuleTriggerEngine>();
  Config config;
  auto rules = New<ConfigList>();
  auto rule = New<ConfigMap>();
  rule->Set("trigger", New<ConfigValue>("触发"));
  auto candidates = New<ConfigList>();
  candidates->Append(New<ConfigValue>("规则候选"));
  rule->Set("candidates", candidates);
  rules->Append(rule);
  config.SetItem("predict_trigger_rules", rules);
  rule_engine->LoadFromConfig(&config);

  PredictEngine engine(user_db, nullptr, rule_engine, 0, 3, 0, 0, true, true, 2,
                       UserRulePriority::Auto);
  ASSERT_TRUE(engine.Predict(nullptr, "触发"));
  ASSERT_GE(engine.num_candidates(), 2);
  // Rule candidate should be promoted before old learned candidates
  EXPECT_EQ("规则候选", engine.candidates(0));
  EXPECT_EQ("旧学习", engine.candidates(1));
}

TEST(RimePredictTest, RuleMatchTypePrefix) {
  RuleTriggerEngine rule_engine;

  Config config;
  auto rules = New<ConfigList>();
  auto rule = New<ConfigMap>();
  rule->Set("trigger", New<ConfigValue>("周"));
  rule->Set("match_type", New<ConfigValue>("prefix"));
  auto candidates = New<ConfigList>();
  candidates->Append(New<ConfigValue>("周期"));
  candidates->Append(New<ConfigValue>("周报"));
  rule->Set("candidates", candidates);
  rules->Append(rule);
  config.SetItem("predict_trigger_rules", rules);
  rule_engine.LoadFromConfig(&config);

  // "周" with prefix should match "周期"
  auto matched = rule_engine.Match("周期", "general");
  ASSERT_FALSE(matched.empty());
  EXPECT_EQ("周期", matched[0]);

  // "周" with prefix should match "周报"
  matched = rule_engine.Match("周报", "general");
  ASSERT_FALSE(matched.empty());
  EXPECT_EQ("周报", matched[0]);

  // "周" with prefix matches anything starting with "周"
  matched = rule_engine.Match("周好", "general");
  ASSERT_FALSE(matched.empty());  // "周好" starts with "周"

  // "周" should NOT match unrelated word "好"
  matched = rule_engine.Match("好", "general");
  EXPECT_TRUE(matched.empty());
}

TEST(RimePredictTest, RuleMatchTypeSuffix) {
  RuleTriggerEngine rule_engine;

  Config config;
  auto rules = New<ConfigList>();
  auto rule = New<ConfigMap>();
  rule->Set("trigger", New<ConfigValue>("好"));
  rule->Set("match_type", New<ConfigValue>("suffix"));
  auto candidates = New<ConfigList>();
  candidates->Append(New<ConfigValue>("早上好"));
  candidates->Append(New<ConfigValue>("晚上好"));
  rule->Set("candidates", candidates);
  rules->Append(rule);
  config.SetItem("predict_trigger_rules", rules);
  rule_engine.LoadFromConfig(&config);

  // "好" with suffix should match "早上好"
  auto matched = rule_engine.Match("早上好", "general");
  ASSERT_FALSE(matched.empty());
  EXPECT_EQ("早上好", matched[0]);

  // "好" with suffix should match "晚上好"
  matched = rule_engine.Match("晚上好", "general");
  ASSERT_FALSE(matched.empty());
  EXPECT_EQ("晚上好", matched[0]);

  // "好" with suffix matches anything ending with "好"
  matched = rule_engine.Match("周好", "general");
  ASSERT_FALSE(matched.empty());  // "周好" ends with "好"

  // "好" should NOT match unrelated word "周"
  matched = rule_engine.Match("周", "general");
  EXPECT_TRUE(matched.empty());
}

TEST(RimePredictTest, RuleMatchTypeContains) {
  RuleTriggerEngine rule_engine;

  Config config;
  auto rules = New<ConfigList>();
  auto rule = New<ConfigMap>();
  rule->Set("trigger", New<ConfigValue>("开会"));
  rule->Set("match_type", New<ConfigValue>("contains"));
  auto candidates = New<ConfigList>();
  candidates->Append(New<ConfigValue>("下午开会"));
  candidates->Append(New<ConfigValue>("早上有开会"));
  rule->Set("candidates", candidates);
  rules->Append(rule);
  config.SetItem("predict_trigger_rules", rules);
  rule_engine.LoadFromConfig(&config);

  // "开会" with contains should match "下午开会"
  auto matched = rule_engine.Match("下午开会", "general");
  ASSERT_FALSE(matched.empty());
  EXPECT_EQ("下午开会", matched[0]);
}

TEST(RimePredictTest, RuleMatchTypeExact) {
  RuleTriggerEngine rule_engine;

  Config config;
  auto rules = New<ConfigList>();
  auto rule = New<ConfigMap>();
  rule->Set("trigger", New<ConfigValue>("周报"));
  rule->Set("match_type", New<ConfigValue>("exact"));
  auto candidates = New<ConfigList>();
  candidates->Append(New<ConfigValue>("本周工作总结"));
  rule->Set("candidates", candidates);
  rules->Append(rule);
  config.SetItem("predict_trigger_rules", rules);
  rule_engine.LoadFromConfig(&config);

  // Exact match
  auto matched = rule_engine.Match("周报", "general");
  ASSERT_FALSE(matched.empty());
  EXPECT_EQ("本周工作总结", matched[0]);

  // "周期" should NOT match "周报" with exact type
  matched = rule_engine.Match("周期", "general");
  EXPECT_TRUE(matched.empty());
}

TEST(RimePredictTest, RuleScenesAllowlist) {
  RuleTriggerEngine rule_engine;

  Config config;
  auto rules = New<ConfigList>();
  // Rule for programming scene only
  auto prog_rule = New<ConfigMap>();
  prog_rule->Set("trigger", New<ConfigValue>("gitprog"));
  prog_rule->Set("scenes", New<ConfigList>());
  As<ConfigList>(prog_rule->Get("scenes"))
      ->Append(New<ConfigValue>("programming"));
  auto prog_candidates = New<ConfigList>();
  prog_candidates->Append(New<ConfigValue>("git_commit"));
  prog_rule->Set("candidates", prog_candidates);
  rules->Append(prog_rule);

  // Rule for all scenes
  auto all_rule = New<ConfigMap>();
  all_rule->Set("trigger", New<ConfigValue>("gitalways"));
  auto all_candidates = New<ConfigList>();
  all_candidates->Append(New<ConfigValue>("git_status"));
  all_rule->Set("candidates", all_candidates);
  rules->Append(all_rule);

  config.SetItem("predict_trigger_rules", rules);
  rule_engine.LoadFromConfig(&config);

  // In programming scene, both rules should match
  auto matched = rule_engine.Match("gitprog", "programming");
  ASSERT_FALSE(matched.empty());
  EXPECT_EQ("git_commit", matched[0]);

  // In general scene, only the no-scene rule should match
  matched = rule_engine.Match("gitalways", "general");
  ASSERT_FALSE(matched.empty());
  EXPECT_EQ("git_status", matched[0]);

  // In programming scene, no-scene rule should also match
  matched = rule_engine.Match("gitalways", "programming");
  ASSERT_FALSE(matched.empty());
  EXPECT_EQ("git_status", matched[0]);

  // In chat scene, only the no-scene rule should match
  matched = rule_engine.Match("gitalways", "chat");
  ASSERT_FALSE(matched.empty());
  EXPECT_EQ("git_status", matched[0]);

  // In chat scene, scene-restricted rule should NOT match
  matched = rule_engine.Match("gitprog", "chat");
  EXPECT_TRUE(matched.empty());
}

TEST(RimePredictTest, RuleMonthDayRangeBasic) {
  RuleTriggerEngineForTest rule_engine;

  // Test month-day range within same month
  TriggerRule test_rule;
  test_rule.trigger = "test";
  test_rule.match_type = MatchType::Exact;
  test_rule.month_day_start = "01-15";
  test_rule.month_day_end = "01-20";
  test_rule.candidate = "test";

  set<string> tags;

  // Jan 17 should match
  std::tm jan_17 = {};
  jan_17.tm_mon = 0;  // January
  jan_17.tm_mday = 17;
  EXPECT_TRUE(
      rule_engine.MatchRule(test_rule, "test", "general", tags, jan_17));

  // Jan 10 should NOT match (before range)
  std::tm jan_10 = jan_17;
  jan_10.tm_mday = 10;
  EXPECT_FALSE(
      rule_engine.MatchRule(test_rule, "test", "general", tags, jan_10));

  // Jan 25 should NOT match (after range)
  std::tm jan_25 = jan_17;
  jan_25.tm_mday = 25;
  EXPECT_FALSE(
      rule_engine.MatchRule(test_rule, "test", "general", tags, jan_25));

  // Empty range should always match
  test_rule.month_day_start = "";
  test_rule.month_day_end = "";
  EXPECT_TRUE(
      rule_engine.MatchRule(test_rule, "test", "general", tags, jan_17));
}

TEST(RimePredictTest, RuleMonthDayRangeCrossYear) {
  RuleTriggerEngineForTest rule_engine;

  // Test cross-year range like Dec 25 to Jan 5
  TriggerRule test_rule;
  test_rule.trigger = "holiday";
  test_rule.match_type = MatchType::Exact;
  test_rule.month_day_start = "12-25";
  test_rule.month_day_end = "01-05";
  test_rule.candidate = "test";

  set<string> tags;

  // Dec 28 should match (within range)
  std::tm dec_28 = {};
  dec_28.tm_mon = 11;  // December
  dec_28.tm_mday = 28;
  EXPECT_TRUE(
      rule_engine.MatchRule(test_rule, "holiday", "general", tags, dec_28));

  // Dec 20 should NOT match (before range)
  std::tm dec_20 = dec_28;
  dec_20.tm_mday = 20;
  EXPECT_FALSE(
      rule_engine.MatchRule(test_rule, "holiday", "general", tags, dec_20));

  // Jan 3 should match (within range)
  std::tm jan_3 = {};
  jan_3.tm_mon = 0;  // January
  jan_3.tm_mday = 3;
  EXPECT_TRUE(
      rule_engine.MatchRule(test_rule, "holiday", "general", tags, jan_3));

  // Jan 10 should NOT match (after range)
  std::tm jan_10 = jan_3;
  jan_10.tm_mday = 10;
  EXPECT_FALSE(
      rule_engine.MatchRule(test_rule, "holiday", "general", tags, jan_10));
}

TEST(RimePredictTest, RuleCombinedMatchTypeAndScenes) {
  RuleTriggerEngine rule_engine;

  Config config;
  auto rules = New<ConfigList>();
  auto rule = New<ConfigMap>();
  rule->Set("trigger", New<ConfigValue>("git"));
  rule->Set("match_type", New<ConfigValue>("exact"));
  rule->Set("scenes", New<ConfigList>());
  As<ConfigList>(rule->Get("scenes"))->Append(New<ConfigValue>("programming"));
  auto candidates = New<ConfigList>();
  candidates->Append(New<ConfigValue>("git专业命令"));
  rule->Set("candidates", candidates);
  rules->Append(rule);
  config.SetItem("predict_trigger_rules", rules);
  rule_engine.LoadFromConfig(&config);

  // Should match in programming scene
  auto matched = rule_engine.Match("git", "programming");
  ASSERT_FALSE(matched.empty());
  EXPECT_EQ("git专业命令", matched[0]);

  // Should NOT match in chat scene
  matched = rule_engine.Match("git", "chat");
  EXPECT_TRUE(matched.empty());
}

TEST(RimePredictTest, TemplateTimeGreeting) {
  RuleTriggerEngine rule_engine;

  Config config;
  auto rules = New<ConfigList>();
  auto template_rule = New<ConfigMap>();
  template_rule->Set("template", New<ConfigValue>("time_greeting"));
  template_rule->Set("base_priority", New<ConfigValue>(200));

  auto items = New<ConfigList>();
  auto morning = New<ConfigMap>();
  morning->Set("trigger", New<ConfigValue>("早"));
  // 不设置 hour_min/hour_max，这样任何时间都能匹配
  auto morning_candidates = New<ConfigList>();
  morning_candidates->Append(New<ConfigValue>("早上好"));
  morning_candidates->Append(New<ConfigValue>("早安"));
  morning->Set("candidates", morning_candidates);
  items->Append(morning);

  auto noon = New<ConfigMap>();
  noon->Set("trigger", New<ConfigValue>("午"));
  auto noon_candidates = New<ConfigList>();
  noon_candidates->Append(New<ConfigValue>("中午好"));
  noon->Set("candidates", noon_candidates);
  items->Append(noon);

  template_rule->Set("items", items);
  rules->Append(template_rule);
  config.SetItem("predict_trigger_rules", rules);
  rule_engine.LoadFromConfig(&config);

  // 模板应该展开成 3 条规则（2个早上 + 1个中午）
  // 当用户输入 "早" 时，应该建议 "早上好" 和 "早安"
  auto matched = rule_engine.Match("早", "general");
  ASSERT_FALSE(matched.empty());
  EXPECT_EQ(2, matched.size());
  EXPECT_EQ("早上好", matched[0]);
  EXPECT_EQ("早安", matched[1]);

  // 当用户输入 "午" 时，应该建议 "中午好"
  matched = rule_engine.Match("午", "general");
  ASSERT_FALSE(matched.empty());
  EXPECT_EQ("中午好", matched[0]);
}

TEST(RimePredictTest, TemplateHolidayGreeting) {
  RuleTriggerEngine rule_engine;

  Config config;
  auto rules = New<ConfigList>();
  auto template_rule = New<ConfigMap>();
  template_rule->Set("template", New<ConfigValue>("holiday_greeting"));
  template_rule->Set("base_priority", New<ConfigValue>(150));

  auto holidays = New<ConfigList>();
  holidays->Append(New<ConfigValue>("春节"));
  holidays->Append(New<ConfigValue>("中秋"));
  holidays->Append(New<ConfigValue>("端午"));
  template_rule->Set("holidays", holidays);
  template_rule->Set("candidate_template", New<ConfigValue>("{holiday}快乐"));
  // Explicitly request the legacy, unconditional phrase-generator mode.
  template_rule->Set("calendar_only", New<ConfigValue>(false));

  rules->Append(template_rule);
  config.SetItem("predict_trigger_rules", rules);
  rule_engine.LoadFromConfig(&config);

  // 模板应该展开成 3 条规则
  // trigger 默认是节日名本身，candidate 是 "{holiday}快乐"
  // 当用户输入 "春节" 时，应该建议 "春节快乐"
  auto matched = rule_engine.Match("春节", "general");
  ASSERT_FALSE(matched.empty());
  EXPECT_EQ("春节快乐", matched[0]);

  matched = rule_engine.Match("中秋", "general");
  ASSERT_FALSE(matched.empty());
  EXPECT_EQ("中秋快乐", matched[0]);

  matched = rule_engine.Match("端午", "general");
  ASSERT_FALSE(matched.empty());
  EXPECT_EQ("端午快乐", matched[0]);
}

TEST(RimePredictTest, TemplateWeekdayReminder) {
  RuleTriggerEngine rule_engine;

  Config config;
  auto rules = New<ConfigList>();
  auto template_rule = New<ConfigMap>();
  template_rule->Set("template", New<ConfigValue>("weekday_reminder"));
  template_rule->Set("base_priority", New<ConfigValue>(120));

  auto items = New<ConfigList>();
  auto monday = New<ConfigMap>();
  monday->Set("trigger", New<ConfigValue>("周报"));
  // 不设置 weekday，这样任何日期都能匹配
  auto monday_candidates = New<ConfigList>();
  monday_candidates->Append(New<ConfigValue>("记得写周报"));
  monday->Set("candidates", monday_candidates);
  items->Append(monday);

  auto friday = New<ConfigMap>();
  friday->Set("trigger", New<ConfigValue>("总结"));
  auto friday_candidates = New<ConfigList>();
  friday_candidates->Append(New<ConfigValue>("周总结"));
  friday->Set("candidates", friday_candidates);
  items->Append(friday);

  template_rule->Set("items", items);
  rules->Append(template_rule);
  config.SetItem("predict_trigger_rules", rules);
  rule_engine.LoadFromConfig(&config);

  // 模板应该展开成 2 条规则
  // 当用户输入 "周报" 时，应该建议 "记得写周报"
  auto matched = rule_engine.Match("周报", "general");
  ASSERT_FALSE(matched.empty());
  EXPECT_EQ("记得写周报", matched[0]);

  matched = rule_engine.Match("总结", "general");
  ASSERT_FALSE(matched.empty());
  EXPECT_EQ("周总结", matched[0]);
}

TEST(RimePredictTest, LoadFromConfigReadsPredictorNamespace) {
  // Verify that predict_trigger_rules nested under predictor/ is loaded.
  // This matches the real schema config layout used in production.
  RuleTriggerEngine rule_engine;

  Config config;
  auto rules = New<ConfigList>();
  auto rule = New<ConfigMap>();
  rule->Set("trigger", New<ConfigValue>("我没"));
  auto candidates = New<ConfigList>();
  candidates->Append(New<ConfigValue>("token"));
  candidates->Append(New<ConfigValue>("余额"));
  rule->Set("candidates", candidates);
  rules->Append(rule);

  auto trigger_map = New<ConfigMap>();
  trigger_map->Set("rules", rules);

  auto predictor_map = New<ConfigMap>();
  predictor_map->Set("predict_trigger_rules", trigger_map);

  config.SetItem("predictor", predictor_map);
  rule_engine.LoadFromConfig(&config);

  auto matched = rule_engine.Match("我没", "general");
  ASSERT_FALSE(matched.empty());
  EXPECT_EQ("token", matched[0]);
  ASSERT_GE(matched.size(), 2u);
  EXPECT_EQ("余额", matched[1]);
}

TEST_F(PredictContextTest,
       MigrationDeduplicatesExactWordsAndPreservesQuerySpaces) {
  Seed("查询", {{"候选", 9.0, 9, 9.0, 100}, {"候选", 1.0, -1, 0.0, 200}});
  Seed("查询 ", {{"合法尾空格", 1.0, 1, 1.0, 150}});
  Open();
  vector<Prediction> records;
  ASSERT_TRUE(db_->LookupPredictions("查询", &records));
  ASSERT_EQ(1u, records.size());
  EXPECT_EQ(-1, records[0].commits);
  EXPECT_EQ(200u, records[0].tick);
  EXPECT_EQ(1.0, records[0].count);
  ASSERT_TRUE(db_->LookupPredictions("查询 ", &records));
  ASSERT_EQ(1u, records.size());
  EXPECT_EQ("合法尾空格", records[0].word);
}

TEST_F(PredictContextTest, ContextSnapshotCompactRoundTripPreservesMetadata) {
  Seed("__chain__:问题\n什么", {{"时候", 1.9, 3, 1.9, 1796568525}});
  Seed("__scene__:general|__chain__:一套\n模板",
       {{"系统", 1.9, 3, 1.9, 1796568599}});
  Seed("__scene__:office|请查收", {{"附件", 0.5, 2, 0.5, 1796568600}});
  Seed("什么", {{"时候", 1.9, 3, 1.9, 1796568525}});
  Open();
  const path snapshot{db_path_.string() + ".context.txt"};
  const path ordinary_snapshot{db_path_.string() + ".txt"};
  const path restored_path{db_path_.string() + ".restored"};
  ScopedPathCleaner snapshot_cleaner(snapshot);
  ScopedPathCleaner ordinary_cleaner(ordinary_snapshot);
  ScopedDbCleaner restored_cleaner(restored_path);
  ASSERT_TRUE(db_->BackupContext(snapshot));
  std::ifstream in(snapshot.string());
  std::stringstream contents;
  contents << in.rdbuf();
  EXPECT_NE(string::npos,
            contents.str().find(
                "context_chain:(\"问题\").(\"什么\")=word:(\"时候\")\t"
                "scene=general\tc=3 d=1.9 t=1796568525\n"));
  EXPECT_NE(string::npos,
            contents.str().find(
                "context_chain:(\"一套\").(\"模板\")=word:(\"系统\")\t"
                "scene=general\tc=3 d=1.9 t=1796568599\n"));
  EXPECT_NE(string::npos,
            contents.str().find("scene_query\tscene=office\tquery=请查收\t"
                                "word=附件\tc=2 d=0.5 t=1796568600\n"));
  EXPECT_EQ(string::npos, contents.str().find("context_chain_item="));
  PredictDb restored(restored_path);
  ASSERT_TRUE(restored.valid());
  ASSERT_TRUE(restored.RestoreContext(snapshot));
  const vector<std::pair<string, string>> keys = {
      {"__chain__:问题\n什么", "__scene__:general|__chain__:问题\n什么"},
      {"__scene__:general|__chain__:一套\n模板",
       "__scene__:general|__chain__:一套\n模板"},
      {"__scene__:office|请查收", "__scene__:office|请查收"}};
  for (const auto& key : keys) {
    vector<Prediction> before;
    vector<Prediction> after;
    ASSERT_TRUE(db_->LookupPredictions(key.first, &before));
    ASSERT_TRUE(restored.LookupPredictions(key.second, &after));
    ASSERT_EQ(1u, after.size());
    EXPECT_EQ(before[0].word, after[0].word);
    EXPECT_EQ(before[0].commits, after[0].commits);
    EXPECT_DOUBLE_EQ(before[0].dee, after[0].dee);
    EXPECT_DOUBLE_EQ(before[0].count, after[0].count);
    EXPECT_EQ(before[0].tick, after[0].tick);
  }
  ASSERT_TRUE(db_->Backup(ordinary_snapshot));
  std::ifstream ordinary(ordinary_snapshot.string());
  std::stringstream ordinary_contents;
  ordinary_contents << ordinary.rdbuf();
  EXPECT_NE(string::npos, ordinary_contents.str().find(
                              "什么\t时候\tc=3 d=1.9 t=1796568525\n"));
  EXPECT_EQ(string::npos, ordinary_contents.str().find("context_chain"));
}

TEST_F(PredictContextTest, ContextSnapshotReadsLegacySpaceAndTabMetadata) {
  Open();
  const path snapshot{db_path_.string() + ".context.txt"};
  ScopedPathCleaner snapshot_cleaner(snapshot);
  {
    std::ofstream out(snapshot.string());
    out << "\xEF\xBB\xBF# Rime predict context dictionary\r\n"
           "context_chain\tcontext_chain_item=问题\tcontext_chain_item=什么\t"
           "word=时候\tc=3 d=1.9 t=1796568525\r\n"
           "scene_context_chain\tscene=general\tcontext_chain_item=一套\t"
           "context_chain_item=模板\tword=系统\tc=4\td=2.5\tt=1796568599\r\n"
           "scene_query\tscene=office\tquery=请查收\tword=附件\t"
           "c=2 d=0.5 t=1796568600\r\n";
  }
  ASSERT_TRUE(db_->RestoreContext(snapshot));
  vector<Prediction> records;
  ASSERT_TRUE(db_->LookupPredictions("__scene__:general|__chain__:问题\n什么",
                                     &records));
  ASSERT_EQ(1u, records.size());
  EXPECT_EQ("时候", records[0].word);
  EXPECT_EQ(3, records[0].commits);
  EXPECT_DOUBLE_EQ(1.9, records[0].dee);
  EXPECT_DOUBLE_EQ(1.9, records[0].count);
  EXPECT_EQ(1796568525u, records[0].tick);
  ASSERT_TRUE(db_->LookupPredictions("__scene__:general|__chain__:一套\n模板",
                                     &records));
  ASSERT_EQ(1u, records.size());
  EXPECT_EQ(4, records[0].commits);
  EXPECT_DOUBLE_EQ(2.5, records[0].dee);
  EXPECT_EQ(1796568599u, records[0].tick);
  ASSERT_TRUE(db_->LookupPredictions("__scene__:office|请查收", &records));
  ASSERT_EQ(1u, records.size());
  EXPECT_DOUBLE_EQ(0.5, records[0].dee);
  EXPECT_EQ(1796568600u, records[0].tick);
}

TEST_F(PredictContextTest, ContextSnapshotMixedFormatsKeepNewestDelete) {
  Open();
  const path snapshot{db_path_.string() + ".context.txt"};
  ScopedPathCleaner snapshot_cleaner(snapshot);
  {
    std::ofstream out(snapshot.string());
    out << "# Rime predict context dictionary\n"
           "context_chain\tcontext_chain_item=甲\tcontext_chain_item=乙\t"
           "word=丙\tc=999 d=99 t=200\n"
           "context_chain:(甲).(乙)=word:(\"丙\")\tc=-1 d=0 t=201\n"
           "context_chain\tcontext_chain_item=甲\tcontext_chain_item=乙\t"
           "word=丙\tc=999 d=99 t=201\n"
           "context_chain:(甲).(乙)=word:(丙)\tc=999 d=99 t=200\n";
  }
  for (int i = 0; i < 3; ++i) {
    ASSERT_TRUE(db_->RestoreContext(snapshot));
    vector<Prediction> records;
    ASSERT_TRUE(
        db_->LookupPredictions("__scene__:general|__chain__:甲\n乙", &records));
    ASSERT_EQ(1u, records.size());
    EXPECT_EQ(-1, records[0].commits);
    EXPECT_EQ(201u, records[0].tick);
    EXPECT_DOUBLE_EQ(0.0, records[0].dee);
  }
  ASSERT_TRUE(db_->BackupContext(snapshot));
  std::ifstream in(snapshot.string());
  string line;
  vector<string> rows;
  while (std::getline(in, line)) {
    if (!line.empty() && line[0] != '#')
      rows.push_back(line);
  }
  ASSERT_EQ(1u, rows.size());
  EXPECT_EQ(
      "context_chain:(\"甲\").(\"乙\")=word:(\"丙\")\t"
      "scene=general\tc=-1 d=0 t=201",
      rows[0]);
}

TEST_F(PredictContextTest, ContextSnapshotRejectsMalformedCompactChains) {
  Open();
  const path snapshot{db_path_.string() + ".context.txt"};
  ScopedPathCleaner snapshot_cleaner(snapshot);
  {
    std::ofstream out(snapshot.string());
    out << "# Rime predict context dictionary\n";
    for (const auto& row :
         {"context_chain:()=word:(坏)",
          "context_chain:(甲).()=word:(坏)",
          "context_chain:(甲)(乙)=word:(坏)",
          "context_chain:(甲).(乙)=word:坏",
          "context_chain:(甲).(乙)=word:(坏))",
          "context_chain:(甲).(乙).=word:(坏)",
          "context_chain:(甲.乙)=word:(坏)",
          "context_chain:(甲)=word:()",
          "context_chain:(甲)=word:(\"\")",
          "context_chain:(甲)=word:(\"坏)",
          "context_chain:(甲)=word:(坏\")",
          "context_chain:(甲)=word:(\"坏\"词\")",
          "context_chain:(甲)=word:(\"坏。\")",
          "context_chain:(\"\")=word:(坏)",
          "context_chain:(\"甲)=word:(坏)",
          "context_chain:(甲\")=word:(坏)",
          "context_chain:(\"甲\"词\")=word:(坏)",
          "context_chain:(\"甲。\")=word:(坏)",
          "context_chain:(\"甲\").(\")=word:(坏)",
          "scene_context_chain:(甲).(乙)=word:(坏)\tscene=bad scene",
          "context_chain:(甲).(乙)=word:(坏)\tscene=bad|scene",
          "context_chain:(甲，乙)=word:(坏)",
          "context_chain:(甲).(乙)=word:(坏。)",
          "scene_query:(甲).(乙)=word:(坏)\tscene=general",
          "unknown:(甲).(乙)=word:(坏)",
          "context_chain:(甲).(乙)=word:(丙)"}) {
      out << row << "\tc=1 d=1 t=200\n";
    }
  }
  ASSERT_TRUE(db_->RestoreContext(snapshot));
  ASSERT_TRUE(db_->BackupContext(snapshot));
  std::ifstream in(snapshot.string());
  string line;
  vector<string> rows;
  while (std::getline(in, line)) {
    if (!line.empty() && line[0] != '#')
      rows.push_back(line);
  }
  ASSERT_EQ(1u, rows.size());
  EXPECT_EQ(
      "context_chain:(\"甲\").(\"乙\")=word:(\"丙\")\t"
      "scene=general\tc=1 d=1 t=200",
      rows[0]);
}

TEST_F(PredictContextTest, ContextSnapshotPreservesSpacesAndChainBoundaries) {
  Seed("__chain__: 前文 Hello  \n world 中文 \n 尾 Tail ",
       {{" 预测 Hello  world 词 ", 0.5, 2, 0.5, 200}});
  Seed("__chain__:前文 Hello world 中文\n尾 Tail",
       {{"另一 Other 词", 1.0, 1, 1.0, 201}});
  Seed("__scene__:general|__chain__: Office 前文 \n template  模板 ",
       {{" 一 套  System 系统 ", 1.9, 3, 1.9, 202}});
  Open();
  const path snapshot{db_path_.string() + ".context.txt"};
  const path restored_path{db_path_.string() + ".restored"};
  ScopedPathCleaner snapshot_cleaner(snapshot);
  ScopedDbCleaner restored_cleaner(restored_path);
  ASSERT_TRUE(db_->BackupContext(snapshot));
  std::ifstream in(snapshot.string());
  std::stringstream contents;
  contents << in.rdbuf();
  EXPECT_NE(string::npos,
            contents.str().find(
                "context_chain:(\" 前文 Hello  \").(\" world 中文 \")."
                "(\" 尾 Tail \")=word:(\" 预测 Hello  world 词 \")\t"
                "scene=general\tc=2 d=0.5 t=200\n"));
  EXPECT_NE(string::npos,
            contents.str().find(
                "context_chain:(\" Office 前文 \")."
                "(\" template  模板 \")=word:(\" 一 套  System 系统 \")\t"
                "scene=general\t"
                "c=3 d=1.9 t=202\n"));
  PredictDb restored(restored_path);
  ASSERT_TRUE(restored.RestoreContext(snapshot));
  vector<Prediction> records;
  ASSERT_TRUE(restored.LookupPredictions(
      "__scene__:general|__chain__: 前文 Hello  \n world 中文 \n 尾 Tail ",
      &records));
  ASSERT_EQ(1u, records.size());
  EXPECT_EQ(" 预测 Hello  world 词 ", records[0].word);
  EXPECT_DOUBLE_EQ(0.5, records[0].dee);
  EXPECT_EQ(200u, records[0].tick);
  ASSERT_TRUE(restored.LookupPredictions(
      "__scene__:general|__chain__:前文 Hello world 中文\n尾 Tail", &records));
  ASSERT_EQ(1u, records.size());
  EXPECT_EQ("另一 Other 词", records[0].word);
  EXPECT_FALSE(restored.LookupPredictions(
      "__scene__:general|__chain__:前文 Hello\nworld 中文\n尾 Tail", &records));
  EXPECT_FALSE(restored.LookupPredictions(
      "__scene__:general|__chain__: 前文 hello  \n world 中文 \n 尾 Tail ",
      &records));
  ASSERT_TRUE(restored.LookupPredictions(
      "__scene__:general|__chain__: Office 前文 \n template  模板 ", &records));
  ASSERT_EQ(1u, records.size());
  EXPECT_EQ(" 一 套  System 系统 ", records[0].word);
  EXPECT_DOUBLE_EQ(1.9, records[0].dee);
  EXPECT_EQ(202u, records[0].tick);
}

TEST_F(PredictContextTest,
       ContextSnapshotReadsQuotedAndUnquotedWordsWithSpaces) {
  Open();
  const path snapshot{db_path_.string() + ".context.txt"};
  ScopedPathCleaner snapshot_cleaner(snapshot);
  const vector<string> rows = {
      ("context_chain\tcontext_chain_item= 前文 Hello  \t"
       "context_chain_item= world 中文 \tword= 预测 hello  world 词 \t"
       "c=2 d=0.5 t=200\n"),
      ("context_chain:( 前文 Hello  ).( world 中文 )="
       "word:( 预测 hello  world 词 )\tc=3 d=1 t=201\n"),
      ("context_chain:( 前文 Hello  ).( world 中文 )="
       "word:(\" 预测 hello  world 词 \")\tc=4 d=1.5 t=202\n"),
      ("context_chain:(\" 前文 Hello  \").(\" world 中文 \")="
       "word:(\" 预测 hello  world 词 \")\tc=5 d=2 t=203\n"),
      ("context_chain:(\" 前文 Hello  \").( world 中文 )="
       "word:(\" 预测 hello  world 词 \")\tc=6 d=2.5 t=204\n"),
      ("context_chain:( 前文 Hello  ).(\" world 中文 \")="
       "word:( 预测 hello  world 词 )\tc=7 d=3 t=205\n")};
  for (size_t i = 0; i < rows.size(); ++i) {
    {
      std::ofstream out(snapshot.string());
      out << "# Rime predict context dictionary\n" << rows[i];
    }
    ASSERT_TRUE(db_->RestoreContext(snapshot));
    vector<Prediction> records;
    ASSERT_TRUE(db_->LookupPredictions(
        "__scene__:general|__chain__: 前文 Hello  \n world 中文 ", &records));
    ASSERT_EQ(1u, records.size());
    EXPECT_EQ(" 预测 hello  world 词 ", records[0].word);
    EXPECT_EQ(static_cast<int>(i) + 2, records[0].commits);
    EXPECT_DOUBLE_EQ(0.5 * (i + 1), records[0].dee);
    EXPECT_DOUBLE_EQ(records[0].dee, records[0].count);
    EXPECT_EQ(200u + i, records[0].tick);
  }
}

TEST_F(PredictContextTest, SnapshotMergeUsesWholeNewestEventAndDeleteWinsTie) {
  Seed("查询", {{"候选", 0.0, -1, 0.0, 200}});
  Open();
  const path snapshot{db_path_.string() + ".predict.txt"};
  ScopedPathCleaner snapshot_cleaner(snapshot);
  auto restore = [&](int commits, double weight, uint64_t tick) {
    {
      std::ofstream out(snapshot.string());
      out << "# Rime predict dictionary\n查询\t候选\tc=" << commits
          << " d=" << weight << " t=" << tick << "\n";
    }
    return db_->Restore(snapshot);
  };
  ASSERT_TRUE(restore(100, 10.0, 100));
  ASSERT_TRUE(restore(100, 10.0, 200));
  vector<Prediction> records;
  ASSERT_TRUE(db_->LookupPredictions("查询", &records));
  ASSERT_EQ(1u, records.size());
  EXPECT_EQ(-1, records[0].commits);
  EXPECT_EQ(0.0, records[0].dee);
  ASSERT_TRUE(restore(1, 0.5, 201));
  ASSERT_TRUE(restore(-1, 0.0, 200));
  ASSERT_TRUE(restore(1, 0.5, 201));
  ASSERT_TRUE(db_->LookupPredictions("查询", &records));
  ASSERT_EQ(1u, records.size());
  EXPECT_EQ(1, records[0].commits);
  EXPECT_EQ(201u, records[0].tick);
  EXPECT_EQ(0.5, records[0].dee);
  EXPECT_EQ(0.5, records[0].count);
}

TEST_F(PredictContextTest, RelearnThenDeleteCannotBeOverriddenByEarlierEvent) {
  Open();
  db_->UpdatePredict("查询", "候选", true);
  db_->UpdatePredict("查询", "候选");
  vector<Prediction> records;
  ASSERT_TRUE(db_->LookupPredictions("查询", &records));
  const uint64_t relearn_tick = records[0].tick;
  db_->UpdatePredict("查询", "候选", true);
  ASSERT_TRUE(db_->LookupPredictions("查询", &records));
  EXPECT_LT(records[0].commits, 0);
  EXPECT_GE(records[0].tick, relearn_tick);
}

TEST_F(PredictContextTest, ConfigurableSceneKeywordsPriorityAndManualOptions) {
  auto predict = Open();
  auto rules = New<RuleTriggerEngine>();
  Config config;
  std::istringstream config_stream(
      "predictor:\n"
      "  scene_detection:\n"
      "    fallback: keywords\n"
      "    inherit_defaults: false\n"
      "    ascii_heuristic: false\n"
      "    keywords:\n"
      "      finance: [财务]\n"
      "      office: [财务]\n"
      "    priority: [finance, office]\n"
      "    options:\n"
      "      office: office_scene\n"
      "      finance: finance_scene\n"
      "  predict_trigger_rules:\n"
      "    rules:\n"
      "      - trigger: 财务测试\n"
      "        scenes: [finance]\n"
      "        candidates: [财务候选]\n");
  ASSERT_TRUE(config.LoadFromStream(config_stream));
  rules->LoadFromConfig(&config);
  predict = New<PredictEngine>(db_, nullptr, rules, 1, 5, 5, 90, true, true, 2,
                               UserRulePriority::Auto, 7200, &config);
  auto* ctx = History({{"phrase", "财务测试"}});
  ASSERT_TRUE(predict->Predict(ctx, "财务测试"));
  EXPECT_EQ("财务候选", predict->candidates(0));
  ctx->set_option("office_scene", true);
  EXPECT_FALSE(predict->Predict(ctx, "财务测试"));
  ctx->set_option("office_scene", false);
  ctx->set_option("finance_scene", true);
  ASSERT_TRUE(predict->Predict(ctx, "财务测试"));
  EXPECT_EQ("财务候选", predict->candidates(0));
  ctx->set_option("finance_scene", false);
  config.SetBool("predictor/scene_detection/enabled", false);
  predict->ConfigureScenes(&config);
  EXPECT_FALSE(predict->Predict(ctx, "财务测试"));
}

TEST_F(PredictContextTest, DefaultChineseProgrammingTriggerSelectsProgramming) {
  const path rule_path{db_path_.string() + ".rules"};
  ScopedPathCleaner rule_cleaner(rule_path);
  auto rules = New<RuleTriggerEngine>();
  ASSERT_TRUE(rules->LoadFromDB(rule_path));
  auto predict = Open(2, rules);
  Config config;
  config.SetString("predictor/scene_detection/fallback", "keywords");
  predict->ConfigureScenes(&config);
  ASSERT_TRUE(predict->Predict(History({{"phrase", "这个函数"}}), "这个函数"));
  const auto words = Words(predict);
  EXPECT_NE(words.end(), std::find(words.begin(), words.end(), "返回值"));
}

namespace {

an<RuleTriggerEngine> MakeSceneProbeRules() {
  Config config;
  std::istringstream stream(
      "predictor:\n  predict_trigger_rules:\n    rules:\n"
      "      - trigger: 场景测试\n        scenes: [chat]\n"
      "        candidates: [chat]\n"
      "      - trigger: 场景测试\n        scenes: [office]\n"
      "        candidates: [office]\n"
      "      - trigger: 场景测试\n        scenes: [programming]\n"
      "        candidates: [programming]\n"
      "      - trigger: 场景测试\n        scenes: [general]\n"
      "        candidates: [general]\n"
      "      - trigger: 场景测试\n        scenes: [finance]\n"
      "        candidates: [finance]\n");
  config.LoadFromStream(stream);
  auto rules = New<RuleTriggerEngine>();
  rules->LoadFromConfig(&config);
  return rules;
}

}  // namespace

TEST_F(PredictContextTest, ClientAppMatchingOverridesOptionsAndIgnoresCase) {
  auto predict = Open(2, MakeSceneProbeRules());
  auto* ctx = History({{"phrase", "场景测试"}});
  ctx->set_option("office_scene", true);
  const vector<std::pair<string, string>> cases = {
      {"org.telegram.desktop", "chat"},
      {"WeChat.EXE", "chat"},
      {"com.tencent.qq", "chat"},
      {"LARK", "office"},
      {"com.openai.Codex", "programming"}};
  for (const auto& item : cases) {
    ctx->set_property("client_app", item.first);
    ASSERT_TRUE(predict->Predict(ctx, "场景测试"));
    EXPECT_EQ(item.second, predict->candidates(0));
  }
}

TEST_F(PredictContextTest, UnmatchedClientUsesOptionsThenGeneral) {
  auto predict = Open(2, MakeSceneProbeRules());
  auto* ctx = History({{"phrase", "这个函数"}});
  ctx->set_property("client_app", "unknown-app");
  ctx->set_option("chat_scene", true);
  ASSERT_TRUE(predict->Predict(ctx, "场景测试"));
  EXPECT_EQ("chat", predict->candidates(0));
  ctx->set_option("chat_scene", false);
  ASSERT_TRUE(predict->Predict(ctx, "场景测试"));
  EXPECT_EQ("general", predict->candidates(0));
  ctx->set_property("client_app", "");
  ASSERT_TRUE(predict->Predict(ctx, "场景测试"));
  EXPECT_EQ("general", predict->candidates(0));
}

TEST_F(PredictContextTest, ScenePriorityAndDisabledAutomaticDetection) {
  auto predict = Open(2, MakeSceneProbeRules());
  Config config;
  std::istringstream stream(
      "predictor:\n  scene_detection:\n    priority: [chat, office]\n");
  ASSERT_TRUE(config.LoadFromStream(stream));
  predict->ConfigureScenes(&config);
  auto* ctx = History({{"phrase", "场景测试"}});
  ctx->set_option("office_scene", true);
  ctx->set_option("chat_scene", true);
  ASSERT_TRUE(predict->Predict(ctx, "场景测试"));
  EXPECT_EQ("chat", predict->candidates(0));
  config.SetBool("predictor/scene_detection/enabled", false);
  predict->ConfigureScenes(&config);
  ctx->set_property("client_app", "codex");
  ASSERT_TRUE(predict->Predict(ctx, "场景测试"));
  EXPECT_EQ("chat", predict->candidates(0));
  ctx->set_option("office_scene", false);
  ctx->set_option("chat_scene", false);
  ASSERT_TRUE(predict->Predict(ctx, "场景测试"));
  EXPECT_EQ("general", predict->candidates(0));
}

TEST_F(PredictContextTest, CustomAppPatternsAndSceneOptionNames) {
  auto predict = Open(2, MakeSceneProbeRules());
  Config config;
  std::istringstream stream(
      "predictor:\n  scene_detection:\n    inherit_defaults: false\n"
      "    priority: [finance, office]\n"
      "    client_apps:\n      finance: [账本, codex]\n"
      "      office: [codex]\n"
      "    options:\n      finance: finance_scene\n");
  ASSERT_TRUE(config.LoadFromStream(stream));
  predict->ConfigureScenes(&config);
  auto* ctx = History({{"phrase", "场景测试"}});
  ctx->set_property("client_app", "账本 Pro");
  ASSERT_TRUE(predict->Predict(ctx, "场景测试"));
  EXPECT_EQ("finance", predict->candidates(0));
  ctx->set_property("client_app", "codex");
  ASSERT_TRUE(predict->Predict(ctx, "场景测试"));
  EXPECT_EQ("finance", predict->candidates(0));
  ctx->set_property("client_app", "");
  ctx->set_option("finance_scene", true);
  ASSERT_TRUE(predict->Predict(ctx, "场景测试"));
  EXPECT_EQ("finance", predict->candidates(0));
  ctx->set_option("finance_scene", false);
  ASSERT_TRUE(predict->Predict(ctx, "场景测试"));
  EXPECT_EQ("general", predict->candidates(0));
}

TEST_F(PredictContextTest, KeywordFallbackIsOptInAndManualGeneralOverridesIt) {
  auto predict = Open(2, MakeSceneProbeRules());
  auto* ctx = History({{"phrase", "这个函数"}});
  ASSERT_TRUE(predict->Predict(ctx, "场景测试"));
  EXPECT_EQ("general", predict->candidates(0));
  Config config;
  config.SetString("predictor/scene_detection/fallback", "keywords");
  predict->ConfigureScenes(&config);
  ASSERT_TRUE(predict->Predict(ctx, "场景测试"));
  EXPECT_EQ("programming", predict->candidates(0));
  ctx->set_option("general_scene", true);
  ASSERT_TRUE(predict->Predict(ctx, "场景测试"));
  EXPECT_EQ("general", predict->candidates(0));
  ctx->set_option("general_scene", false);
  config.SetInt("predictor/scene_detection/history_commits", 0);
  predict->ConfigureScenes(&config);
  ASSERT_TRUE(predict->Predict(ctx, "场景测试"));
  EXPECT_EQ("general", predict->candidates(0));
}

TEST_F(PredictContextTest, CanonicalContextPreservesClientAndCustomOptions) {
  auto predict = Open(2, MakeSceneProbeRules());
  CanonicalPredictorForTest processor(Ticket(engine_.get()), predict);
  auto* ctx = History({{"phrase", "场景测试"}});
  ctx->set_property("client_app", "codex");
  ctx->set_option("finance_scene", true);
  Context canonical;
  processor.PreparePredictionContext(ctx, &canonical);
  EXPECT_EQ("codex", canonical.get_property("client_app"));
  EXPECT_TRUE(canonical.get_option("finance_scene"));
  ASSERT_TRUE(predict->Predict(&canonical, "场景测试"));
  EXPECT_EQ("programming", predict->candidates(0));
  Config config;
  config.SetString("predictor/scene_detection/options/finance",
                   "finance_scene");
  predict->ConfigureScenes(&config);
  ctx->set_property("client_app", "");
  Context manual;
  processor.PreparePredictionContext(ctx, &manual);
  ASSERT_TRUE(predict->Predict(&manual, "场景测试"));
  EXPECT_EQ("finance", predict->candidates(0));
}

TEST_F(PredictContextTest, SceneLearningIsBoundAndGeneralInheritanceIsOneWay) {
  auto predict = Open();
  const vector<string> scenes = {"general", "office", "chat"};
  const vector<string> words = {" general 通用 ", " office 办公 ",
                                " chat 聊天 "};
  for (size_t i = 0; i < scenes.size(); ++i) {
    auto* ctx = History({{"phrase", " 前文 Hello "},
                         {"phrase", " 后文 World "},
                         {"phrase", words[i]}});
    for (const auto& scene : scenes)
      ctx->set_option(scene + "_scene", scene == scenes[i]);
    predict->UpdatePredict(ctx, " 后文 World ", words[i], false);
    vector<Prediction> records;
    for (const string key : {" 后文 World ", " 前文 Hello  后文 World ",
                             "__chain__: 前文 Hello \n 后文 World "}) {
      ASSERT_TRUE(db_->LookupPredictions("__scene__:" + scenes[i] + "|" + key,
                                         &records));
      ASSERT_EQ(1u, records.size());
      EXPECT_EQ(words[i], records[0].word);
      EXPECT_FALSE(db_->LookupPredictions(key, &records));
    }
  }
  for (const string scene : {"general", "office", "chat", "programming"}) {
    for (int mode = 0; mode < 3; ++mode) {
      auto* ctx =
          mode == 0
              ? History(
                    {{"phrase", " 前文 Hello "}, {"phrase", " 后文 World "}})
              : History({{"phrase", mode == 1 ? " 后文 World "
                                              : " 前文 Hello  后文 World "}});
      for (const string option : {"general", "office", "chat", "programming"})
        ctx->set_option(option + "_scene", option == scene);
      ASSERT_TRUE(predict->Predict(ctx, ctx->commit_history().back().text));
      auto actual = Words(predict);
      vector<string> expected = {words[0]};
      if (scene == "office")
        expected.push_back(words[1]);
      if (scene == "chat")
        expected.push_back(words[2]);
      std::sort(actual.begin(), actual.end());
      std::sort(expected.begin(), expected.end());
      EXPECT_EQ(expected, actual) << scene << " mode=" << mode;
    }
  }
}

TEST_F(PredictContextTest, SceneUnspecifiedLearningDefaultsToGeneral) {
  auto predict = Open();
  predict->UpdatePredict("查询", "无上下文", false);
  auto* ctx = History({{"phrase", "查询"}, {"phrase", "未知应用"}});
  ctx->set_property("client_app", "unmatched-client");
  predict->UpdatePredict(ctx, "查询", "未知应用", false);
  Config config;
  config.SetBool("predictor/scene_detection/enabled", false);
  predict->ConfigureScenes(&config);
  ctx->set_property("client_app", "lark");
  predict->UpdatePredict(ctx, "查询", "关闭识别", false);
  vector<Prediction> records;
  ASSERT_TRUE(db_->LookupPredictions("__scene__:general|查询", &records));
  EXPECT_EQ(3u, records.size());
  EXPECT_FALSE(db_->LookupPredictions("查询", &records));
  EXPECT_FALSE(db_->LookupPredictions("__scene__:office|查询", &records));
  ctx->set_option("office_scene", true);
  ASSERT_TRUE(predict->Predict(ctx, "查询"));
  EXPECT_EQ(3u, Words(predict).size());
}

TEST_F(PredictContextTest, SceneDeletionOnlyMasksTheCurrentScene) {
  auto predict = Open();
  for (const string scene : {"general", "office", "chat"}) {
    auto* ctx = History({{"phrase", "甲"},
                         {"phrase", "乙"},
                         {"phrase", scene == "general" ? "共享" : scene}});
    for (const string option : {"general", "office", "chat"})
      ctx->set_option(option + "_scene", option == scene);
    predict->UpdatePredict(ctx, "乙", ctx->commit_history().back().text, false);
  }
  auto* ctx = History({{"phrase", "甲"}, {"phrase", "乙"}});
  ctx->set_option("chat_scene", false);
  ctx->set_option("office_scene", true);
  predict->UpdatePredict(ctx, "乙", "共享", true);
  ASSERT_TRUE(predict->Predict(ctx, "乙"));
  EXPECT_EQ((vector<string>{"office"}), Words(predict));
  vector<Prediction> records;
  ASSERT_TRUE(
      db_->LookupPredictions("__scene__:general|__chain__:甲\n乙", &records));
  EXPECT_GT(records[0].commits, 0);
  for (const string scene : {"general", "chat"}) {
    ctx->set_option("office_scene", false);
    ctx->set_option("general_scene", scene == "general");
    ctx->set_option("chat_scene", scene == "chat");
    ASSERT_TRUE(predict->Predict(ctx, "乙"));
    const auto words = Words(predict);
    EXPECT_NE(words.end(), std::find(words.begin(), words.end(), "共享"));
    EXPECT_EQ(scene == "general" ? 1u : 2u, words.size());
  }
  ctx->set_option("chat_scene", false);
  ctx->set_option("office_scene", true);
  ctx = History({{"phrase", "甲"}, {"phrase", "乙"}, {"phrase", "共享"}});
  predict->UpdatePredict(ctx, "乙", "共享", false);
  ASSERT_TRUE(
      predict->Predict(History({{"phrase", "甲"}, {"phrase", "乙"}}), "乙"));
  EXPECT_EQ(2u, Words(predict).size());
}

TEST_F(PredictContextTest, SceneSpecificLearningOverridesGeneralDeletion) {
  const uint64_t now = std::time(nullptr);
  Seed("__scene__:general|乙", {{"同词", 0, -1, 0, now}});
  Seed("__scene__:office|乙", {{"同词", 1, 1, 1, now - 1}});
  auto predict = Open();
  auto* ctx = History({{"phrase", "乙"}});
  EXPECT_FALSE(predict->Predict(ctx, "乙"));
  ctx->set_option("office_scene", true);
  ASSERT_TRUE(predict->Predict(ctx, "乙"));
  EXPECT_EQ((vector<string>{"同词"}), Words(predict));
  ctx->set_option("office_scene", false);
  ctx->set_option("chat_scene", true);
  EXPECT_FALSE(predict->Predict(ctx, "乙"));
}

TEST_F(PredictContextTest, SceneSnapshotUnifiesTypesAndKeepsScopesIsolated) {
  const path snapshot{db_path_.string() + ".contexts.txt"};
  ScopedPathCleaner cleaner(snapshot);
  std::ofstream(snapshot.string())
      << "# Rime predict context dictionary\n"
         "context_chain\tcontext_chain_item= 前文 Hello \t"
         "context_chain_item= 后文 World \tword= 通用 General \tc=2 d=0.5 "
         "t=200\n"
         "scene_context_chain:(\" 前文 Hello \").(\" 后文 World \")"
         "=word:(\" 办公 Office \")\tscene=office\tc=3 d=1.5 t=201\n"
         "context_chain:(\" 前文 Hello \").(\" 后文 World \")"
         "=word:(\" 聊天 Chat \")\tscene=chat\tc=4 d=2.5 t=202\n"
         "context_chain:(\" 前文 Hello \").(\" 后文 World \")"
         "=word:(\" 通用 General \")\tscene=general\tc=5 d=3.5 t=203\n";
  auto predict = Open();
  ASSERT_TRUE(db_->RestoreContext(snapshot));
  vector<Prediction> records;
  ASSERT_TRUE(db_->LookupPredictions(
      "__scene__:general|__chain__: 前文 Hello \n 后文 World ", &records));
  ASSERT_EQ(1u, records.size());
  EXPECT_EQ(5, records[0].commits);
  EXPECT_DOUBLE_EQ(3.5, records[0].dee);
  EXPECT_EQ(203u, records[0].tick);
  EXPECT_FALSE(
      db_->LookupPredictions("__chain__: 前文 Hello \n 后文 World ", &records));
  for (const string scene : {"general", "office", "chat", "programming"}) {
    auto* ctx =
        History({{"phrase", " 前文 Hello "}, {"phrase", " 后文 World "}});
    for (const string option : {"general", "office", "chat", "programming"})
      ctx->set_option(option + "_scene", option == scene);
    ASSERT_TRUE(predict->Predict(ctx, " 后文 World "));
    auto actual = Words(predict);
    vector<string> expected = {" 通用 General "};
    if (scene == "office")
      expected.push_back(" 办公 Office ");
    if (scene == "chat")
      expected.push_back(" 聊天 Chat ");
    std::sort(actual.begin(), actual.end());
    std::sort(expected.begin(), expected.end());
    EXPECT_EQ(expected, actual) << scene;
  }
  ASSERT_TRUE(db_->BackupContext(snapshot));
  std::ifstream input(snapshot.string());
  string line;
  size_t rows = 0;
  while (std::getline(input, line)) {
    if (line.empty() || line[0] == '#')
      continue;
    ++rows;
    EXPECT_EQ(0u, line.find("context_chain:"));
    EXPECT_NE(string::npos, line.find("\tscene="));
    EXPECT_EQ(string::npos, line.find("scene_context_chain"));
  }
  EXPECT_EQ(3u, rows);
}

TEST_F(PredictContextTest,
       SceneLegacyAliasesMergeWithGeneralWithoutDuplicatingExports) {
  Seed("__chain__:甲\n乙",
       {{"同词", 99, 999, 99, 200}, {"旧通用", 1, 1, 1, 200}});
  Seed("__scene__:general|__chain__:甲\n乙", {{"同词", 0, -1, 0, 201}});
  Seed("__scene__:office|__chain__:甲\n乙", {{"同词", 1, 1, 1, 199}});
  auto predict = Open();
  for (const string scene : {"general", "office", "chat"}) {
    auto* ctx = History({{"phrase", "甲"}, {"phrase", "乙"}});
    ctx->set_option("office_scene", scene == "office");
    ctx->set_option("chat_scene", scene == "chat");
    ASSERT_TRUE(predict->Predict(ctx, "乙"));
    auto actual = Words(predict);
    vector<string> expected = {"旧通用"};
    if (scene == "office")
      expected.push_back("同词");
    std::sort(expected.begin(), expected.end());
    std::sort(actual.begin(), actual.end());
    EXPECT_EQ(expected, actual) << scene;
  }
  const path snapshot{db_path_.string() + ".contexts.txt"};
  ScopedPathCleaner cleaner(snapshot);
  ASSERT_TRUE(db_->BackupContext(snapshot));
  std::ifstream input(snapshot.string());
  string line;
  vector<string> rows;
  while (std::getline(input, line)) {
    if (!line.empty() && line[0] != '#')
      rows.push_back(line);
  }
  ASSERT_EQ(3u, rows.size());
  EXPECT_NE(rows.end(),
            std::find(rows.begin(), rows.end(),
                      "context_chain:(\"甲\").(\"乙\")=word:(\"同词\")\t"
                      "scene=general\tc=-1 d=0 t=201"));
  EXPECT_NE(rows.end(),
            std::find(rows.begin(), rows.end(),
                      "context_chain:(\"甲\").(\"乙\")=word:(\"同词\")\t"
                      "scene=office\tc=1 d=1 t=199"));
}

TEST_F(PredictContextTest, ClientAndOptionScenesAreUsedForLearningKeys) {
  auto predict = Open();
  auto* ctx = History({{"phrase", "甲"}, {"phrase", "乙"}});
  ctx->set_property("client_app", "lark");
  predict->UpdatePredict(ctx, "甲", "乙", false);
  vector<Prediction> records;
  ASSERT_TRUE(db_->LookupPredictions("__scene__:office|甲", &records));
  EXPECT_EQ("乙", records[0].word);
  ctx->set_property("client_app", "unknown-app");
  ctx->set_option("chat_scene", true);
  predict->UpdatePredict(ctx, "甲", "丙", false);
  ASSERT_TRUE(db_->LookupPredictions("__scene__:chat|甲", &records));
  EXPECT_EQ("丙", records[0].word);
}

TEST_F(PredictContextTest, TwoTrainingCommitsAreReusableAfterSplitContext) {
  auto predict = Open();
  predict->UpdatePredict(History({{"phrase", "甲乙"}, {"phrase", "丙"}}),
                         "甲乙", "丙", false);
  vector<Prediction> records;
  EXPECT_FALSE(db_->LookupPredictions("__chain__:甲\n乙", &records));
  auto* ctx = History({{"phrase", "甲"}, {"phrase", "乙"}});
  ASSERT_TRUE(predict->Predict(ctx, "乙"));
  EXPECT_EQ((vector<string>{"丙"}), Words(predict));
  EXPECT_FALSE(db_->LookupPredictions("__chain__:甲\n乙", &records));
  EXPECT_FALSE(Open(1)->Predict(ctx, "乙"));
  for (const string type : {"punct", "raw", "thru"}) {
    EXPECT_FALSE(predict->Predict(
        History({{"phrase", "甲"}, {type, "。"}, {"phrase", "乙"}}), "乙"));
  }
}

TEST_F(PredictContextTest, JoinedContextMatchesRulesThenLastCommitRules) {
  Config config;
  std::istringstream stream(
      "predictor:\n  predict_trigger_rules:\n    rules:\n"
      "      - trigger: 甲乙\n        candidates: [双段规则]\n"
      "      - trigger: 乙\n        candidates: [单段规则]\n");
  ASSERT_TRUE(config.LoadFromStream(stream));
  auto rules = New<RuleTriggerEngine>();
  rules->LoadFromConfig(&config);
  auto* ctx = History({{"phrase", "甲"}, {"phrase", "乙"}});
  for (auto priority : {UserRulePriority::High, UserRulePriority::Auto,
                        UserRulePriority::Low}) {
    auto predict = Open(2, rules, priority);
    ASSERT_TRUE(predict->Predict(ctx, "乙"));
    EXPECT_EQ((vector<string>{"双段规则", "单段规则"}), Words(predict));
  }
  auto single = Open(1, rules);
  ASSERT_TRUE(single->Predict(ctx, "乙"));
  EXPECT_EQ((vector<string>{"单段规则"}), Words(single));
}

TEST_F(PredictContextTest, JoinedContextQueriesStaticFallbackAndCanBeDeleted) {
  const path fallback_path{db_path_.string() + ".fallback"};
  ScopedPathCleaner cleanup(fallback_path);
  predict_legacy::RawData data;
  data["甲乙"] = {{"双段后备", 1.0}};
  data["乙"] = {{"单段后备", 1.0}};
  LegacyPredictDb builder(fallback_path);
  ASSERT_TRUE(builder.Build(data));
  ASSERT_TRUE(builder.Save());
  builder.Close();
  auto fallback = New<LegacyPredictDb>(fallback_path);
  ASSERT_TRUE(fallback->Load());
  auto predict = Open(2, nullptr, UserRulePriority::Auto, 7200, fallback);
  auto* ctx = History({{"phrase", "甲"}, {"phrase", "乙"}});
  ASSERT_TRUE(predict->Predict(ctx, "乙"));
  EXPECT_EQ((vector<string>{"双段后备", "单段后备"}), Words(predict));
  auto single = Open(1, nullptr, UserRulePriority::Auto, 7200, fallback);
  ASSERT_TRUE(single->Predict(ctx, "乙"));
  EXPECT_EQ((vector<string>{"单段后备"}), Words(single));
  predict->UpdatePredict(ctx, "乙", "双段后备", true);
  ASSERT_TRUE(predict->Predict(ctx, "乙"));
  EXPECT_EQ((vector<string>{"单段后备"}), Words(predict));
}

TEST_F(PredictContextTest, JoinedLearningUsesContextSpecificityAndScene) {
  const uint64_t now = std::time(nullptr);
  Seed("乙", {{"单段", 1, 100, 1, now}});
  Seed("甲乙", {{"拼接", 1, 1, 1, now}});
  Seed("__scene__:chat|甲乙", {{"场景拼接", 1, 1, 1, now}});
  auto predict = Open();
  auto* ctx = History({{"phrase", "甲"}, {"phrase", "乙"}});
  ctx->set_option("chat_scene", true);
  ASSERT_TRUE(predict->Predict(ctx, "乙"));
  EXPECT_EQ((vector<string>{"场景拼接", "拼接", "单段"}), Words(predict));
}

TEST_F(PredictContextTest, JoinedAndChainLearningRelearnAfterDeletion) {
  auto predict = Open();
  auto* ctx = History({{"phrase", "甲"}, {"phrase", "乙"}, {"phrase", "丙"}});
  predict->UpdatePredict(ctx, "乙", "丙", false);
  vector<Prediction> records;
  for (const string key : {"乙", "甲乙", "__chain__:甲\n乙"}) {
    ASSERT_TRUE(db_->LookupPredictions("__scene__:general|" + key, &records))
        << key;
    ASSERT_EQ(1u, records.size());
    EXPECT_EQ("丙", records[0].word);
  }
  ctx = History({{"phrase", "甲乙"}});
  ASSERT_TRUE(predict->Predict(ctx, "甲乙"));
  EXPECT_EQ("丙", predict->candidates(0));
  ctx = History({{"phrase", "甲"}, {"phrase", "乙"}});
  predict->UpdatePredict(ctx, "乙", "丙", true);
  EXPECT_FALSE(predict->Predict(ctx, "乙"));
  ctx = History({{"phrase", "甲"}, {"phrase", "乙"}, {"phrase", "丙"}});
  predict->UpdatePredict(ctx, "乙", "丙", false);
  ASSERT_TRUE(
      predict->Predict(History({{"phrase", "甲"}, {"phrase", "乙"}}), "乙"));
  EXPECT_EQ("丙", predict->candidates(0));
}

TEST_F(PredictContextTest, TwoPrecedingCommitsDoNotInventAnUnseenTarget) {
  auto predict = Open();
  auto* ctx = History({{"phrase", "甲"}, {"phrase", "乙"}});
  predict->UpdatePredict(ctx, "甲", "乙", false);
  EXPECT_FALSE(predict->Predict(ctx, "乙"));
}

TEST_F(PredictContextTest, JoinedContextUsesOnlyTheLastTwoCommits) {
  Seed("甲乙", {{"双段词", 1, 1, 1, uint64_t(std::time(nullptr))}});
  auto predict = Open(3);
  ASSERT_TRUE(predict->Predict(
      History({{"phrase", "别的"}, {"phrase", "甲"}, {"phrase", "乙"}}), "乙"));
  EXPECT_EQ("双段词", predict->candidates(0));
  EXPECT_FALSE(predict->Predict(
      History({{"phrase", "甲"}, {"phrase", "别的"}, {"phrase", "乙"}}), "乙"));
}

TEST_F(PredictContextTest, JoinedCanonicalTextWorksAfterTwoTrainingCommits) {
  auto predict = Open();
  CanonicalPredictorForTest processor(Ticket(engine_.get()), predict);
  CommitShadow("我们应该", "我們應該");
  CommitShadow("学习", "學習");
  auto* ctx = engine_->context();
  Context canonical;
  processor.PreparePredictionContext(ctx, &canonical);
  predict->UpdatePredict(&canonical, "我们应该", "学习", false);
  ctx->commit_history().clear();
  CommitShadow("我们", "我們");
  CommitShadow("应该", "應該");
  processor.PreparePredictionContext(ctx, &canonical);
  ASSERT_TRUE(predict->Predict(&canonical, "应该"));
  EXPECT_EQ("学习", predict->candidates(0));
  EXPECT_EQ("應該", ctx->commit_history().back().text);
}

TEST_F(PredictContextTest,
       MixedScriptLearningMatchesAsciiCaseAndBoundarySpaceVariants) {
  const uint64_t now = static_cast<uint64_t>(std::time(nullptr));
  Seed("__scene__:general|Android平台", {{"跨语言候选", 1, 1, 1, now}});
  auto predict = Open();
  for (const string& query :
       {"Android平台", "Android 平台", "android 平台", "ANDROID平台"}) {
    ASSERT_TRUE(predict->Predict(History({{"phrase", query}}), query)) << query;
    EXPECT_EQ((vector<string>{"跨语言候选"}), Words(predict)) << query;
  }
}

TEST_F(PredictContextTest, MixedScriptAliasesPreserveEnglishWordSpaces) {
  const uint64_t now = static_cast<uint64_t>(std::time(nullptr));
  Seed("__scene__:general|New York平台", {{"纽约平台候选", 1, 1, 1, now}});
  auto predict = Open();
  ASSERT_TRUE(predict->Predict(History({{"phrase", "new york 平台"}}),
                               "new york 平台"));
  EXPECT_EQ((vector<string>{"纽约平台候选"}), Words(predict));
  EXPECT_FALSE(
      predict->Predict(History({{"phrase", "newyork 平台"}}), "newyork 平台"));
}

TEST_F(PredictContextTest, MixedScriptSpaceVariantsPreserveOriginalCase) {
  const uint64_t now = static_cast<uint64_t>(std::time(nullptr));
  Seed("__scene__:general|iOS 平台", {{"移动平台", 1, 1, 1, now}});
  auto predict = Open();
  for (const string& query : {"iOS平台", "iOS 平台", "iOS   平台"}) {
    ASSERT_TRUE(predict->Predict(History({{"phrase", query}}), query)) << query;
    EXPECT_EQ((vector<string>{"移动平台"}), Words(predict)) << query;
  }
}

TEST_F(PredictContextTest,
       MixedScriptVariantsDeleteAndRelearnWithoutAliasLearning) {
  auto predict = Open();
  auto* ctx = History({{"phrase", "Android 平台"}, {"phrase", "的"}});
  predict->UpdatePredict(ctx, "Android 平台", "的", false);
  for (const string& query :
       {"Android平台", "Android 平台", "android 平台", "ANDROID平台"}) {
    ASSERT_TRUE(predict->Predict(History({{"phrase", query}}), query)) << query;
    EXPECT_EQ((vector<string>{"的"}), Words(predict)) << query;
  }
  vector<Prediction> records;
  ASSERT_TRUE(
      db_->LookupPredictions("__scene__:general|Android 平台", &records));
  ASSERT_EQ(1u, records.size());
  EXPECT_EQ(1, records.front().commits);
  EXPECT_FALSE(
      db_->LookupPredictions("__scene__:general|Android平台", &records));
  EXPECT_FALSE(
      db_->LookupPredictions("__scene__:general|android 平台", &records));

  ctx = History({{"phrase", "android 平台"}});
  predict->UpdatePredict(ctx, "android 平台", "的", true);
  for (const string& query : {"Android平台", "android 平台"}) {
    EXPECT_FALSE(predict->Predict(History({{"phrase", query}}), query))
        << query;
  }
  ctx = History({{"phrase", "Android 平台"}, {"phrase", "的"}});
  predict->UpdatePredict(ctx, "Android 平台", "的", false);
  ASSERT_TRUE(
      predict->Predict(History({{"phrase", "android 平台"}}), "android 平台"));
  EXPECT_EQ((vector<string>{"的"}), Words(predict));
}

TEST_F(PredictContextTest,
       MixedScriptJoinedVariantsKeepSpecificityAndDeduplicate) {
  const uint64_t now = static_cast<uint64_t>(std::time(nullptr));
  Seed("__scene__:general|平台", {{"单段", 1, 100, 1, now}});
  Seed("__scene__:general|Android平台", {{"拼接", 1, 1, 1, now}});
  Seed("__scene__:general|android 平台", {{"拼接", 1, 1, 1, now}});
  Seed("__scene__:chat|Android平台", {{"场景拼接", 1, 1, 1, now}});
  auto predict = Open();
  auto* ctx = History({{"phrase", "android "}, {"phrase", "平台"}});
  ctx->set_option("chat_scene", true);
  ASSERT_TRUE(predict->Predict(ctx, "平台"));
  EXPECT_EQ((vector<string>{"场景拼接", "拼接", "单段"}), Words(predict));
}

TEST_F(PredictContextTest, DefaultCommitIntervalIncludesExactBoundary) {
  auto predict = Open();
  TimedPredictorForTest processor(Ticket(engine_.get()), predict);
  CommitShadow("甲", "甲");
  processor.Advance(10000);
  CommitShadow("乙", "乙");
  Context context;
  processor.PreparePredictionContext(engine_->context(), &context);
  ASSERT_EQ(2u, context.commit_history().size());
  processor.Advance(10001);
  CommitShadow("丙", "丙");
  processor.PreparePredictionContext(engine_->context(), &context);
  ASSERT_EQ(1u, context.commit_history().size());
  EXPECT_EQ("丙", context.commit_history().back().text);
  EXPECT_EQ(3u, engine_->context()->commit_history().size());
}

TEST_F(PredictContextTest, CommitIntervalMeasuresAdjacentCommitsNotTotalAge) {
  auto predict = Open();
  TimedPredictorForTest processor(Ticket(engine_.get()), predict);
  CommitShadow("甲", "甲");
  processor.Advance(9000);
  CommitShadow("乙", "乙");
  processor.Advance(9000);
  CommitShadow("丙", "丙");
  Context context;
  processor.PreparePredictionContext(engine_->context(), &context);
  EXPECT_EQ(3u, context.commit_history().size());
}

TEST_F(PredictContextTest, ConfiguredCommitIntervalAndDisabledLimits) {
  for (int limit : {20, 0, -10}) {
    engine_->schema()->config()->SetInt("predictor/max_commit_interval_seconds",
                                        limit);
    History({});
    auto predict = Open();
    TimedPredictorForTest processor(Ticket(engine_.get()), predict);
    CommitShadow("甲", "甲");
    processor.Advance(limit > 0 ? 19000 : 3600000);
    CommitShadow("乙", "乙");
    Context context;
    processor.PreparePredictionContext(engine_->context(), &context);
    ASSERT_EQ(2u, context.commit_history().size()) << limit;
    processor.Advance(limit > 0 ? 20001 : 3600000);
    CommitShadow("丙", "丙");
    processor.PreparePredictionContext(engine_->context(), &context);
    EXPECT_EQ(limit > 0 ? 1u : 3u, context.commit_history().size()) << limit;
  }
}

TEST_F(PredictContextTest, CommitTimeoutBlocksLearningButNextPairCanLearn) {
  auto predict = Open();
  auto* ctx = engine_->context();
  ctx->set_option("prediction", true);
  TimedPredictorForTest processor(Ticket(engine_.get()), predict);
  CommitShadow("甲", "甲");
  processor.Advance(11000);
  CommitShadow("乙", "乙");
  vector<Prediction> records;
  EXPECT_FALSE(db_->LookupPredictions("__scene__:general|甲", &records));
  processor.Advance(1000);
  CommitShadow("丙", "丙");
  ASSERT_TRUE(db_->LookupPredictions("__scene__:general|乙", &records));
  EXPECT_EQ("丙", records.front().word);
  EXPECT_FALSE(db_->LookupPredictions("__scene__:general|甲乙", &records));
  EXPECT_FALSE(
      db_->LookupPredictions("__scene__:general|__chain__:甲\n乙", &records));
  EXPECT_FALSE(db_->LookupPredictions("甲", &records));
  EXPECT_FALSE(db_->LookupPredictions("乙", &records));
  EXPECT_FALSE(db_->LookupPredictions("甲乙", &records));
  EXPECT_FALSE(db_->LookupPredictions("__chain__:甲\n乙", &records));
}

TEST_F(PredictContextTest, CommitTimeoutStopsJoinedLookupKeepsLatestLookup) {
  const uint64_t now = std::time(nullptr);
  Seed("甲乙", {{"双段词", 1, 1, 1, now}});
  Seed("乙", {{"单段词", 1, 1, 1, now}});
  auto predict = Open();
  TimedPredictorForTest processor(Ticket(engine_.get()), predict);
  CommitShadow("甲", "甲");
  processor.Advance(11000);
  CommitShadow("乙", "乙");
  Context context;
  processor.PreparePredictionContext(engine_->context(), &context);
  ASSERT_TRUE(predict->Predict(&context, "乙"));
  EXPECT_EQ((vector<string>{"单段词"}), Words(predict));
}

TEST_F(PredictContextTest, CommitTimeoutKeepsCanonicalTextThroughRollover) {
  auto predict = Open();
  TimedPredictorForTest processor(Ticket(engine_.get()), predict);
  for (int i = 0; i < 25; ++i)
    CommitShadow("我们", "我們");
  processor.Advance(11000);
  CommitShadow("应该", "應該");
  processor.Advance(1000);
  CommitShadow("学习", "學習");
  Context context;
  processor.PreparePredictionContext(engine_->context(), &context);
  ASSERT_EQ(2u, context.commit_history().size());
  EXPECT_EQ("应该", context.commit_history().front().text);
  EXPECT_EQ("学习", context.commit_history().back().text);
  EXPECT_EQ("學習", engine_->context()->commit_history().back().text);
  engine_->context()->commit_history().clear();
  CommitShadow("你好", "你好");
  processor.PreparePredictionContext(engine_->context(), &context);
  ASSERT_EQ(1u, context.commit_history().size());
  EXPECT_EQ("你好", context.commit_history().back().text);
}

TEST_F(PredictContextTest, LegacyConfigurationUsesOnlyStaticDatabase) {
  const path root{db_path_.string() + ".resources"};
  ScopedPathCleaner cleanup(root);
  ScopedPredictPaths paths(root);
  const path static_path = root / "user" / "upstream.db";
  predict_legacy::RawData data;
  data["甲乙"] = {{"双段静态词", 1.0}};
  data["乙"] = {{"上游候选", 1.0}, {"另一候选", 0.5}};
  LegacyPredictDb builder(static_path);
  ASSERT_TRUE(builder.Build(data));
  ASSERT_TRUE(builder.Save());
  builder.Close();
  auto* config = engine_->schema()->config();
  config->SetString("predictor/db", "upstream.db");
  config->SetInt("predictor/max_candidates", 1);
  config->SetInt("predictor/max_iterations", 2);
  // New-mode configuration must not silently change the selected backend.
  config->SetString("predictor/rule_db", "must-not-create.db");
  PredictEngineComponent factory;
  an<PredictEngine> predict(factory.Create(Ticket(engine_.get())));
  ASSERT_TRUE(predict);
  EXPECT_EQ(1, predict->max_candidates());
  EXPECT_EQ(2, predict->max_iterations());
  ASSERT_TRUE(
      predict->Predict(History({{"phrase", "甲"}, {"phrase", "乙"}}), "乙"));
  EXPECT_EQ((vector<string>{"上游候选", "另一候选"}), Words(predict));
  predict->UpdatePredict(engine_->context(), "乙", "不会学习", false);
  EXPECT_FALSE(std::filesystem::exists(root / "user" / "predict.userdb"));
  EXPECT_FALSE(std::filesystem::exists(root / "user" / "must-not-create.db"));
}

TEST_F(PredictContextTest, OmittedDatabaseUsesUpstreamSharedDirectoryDefault) {
  const path root{db_path_.string() + ".resources"};
  ScopedPathCleaner cleanup(root);
  ScopedPredictPaths paths(root);
  LegacyPredictDb builder(root / "shared" / "predict.db");
  predict_legacy::RawData data;
  data["乙"] = {{"共享静态词", 1.0}};
  ASSERT_TRUE(builder.Build(data));
  ASSERT_TRUE(builder.Save());
  builder.Close();
  PredictEngineComponent factory;
  an<PredictEngine> predict(factory.Create(Ticket(engine_.get())));
  ASSERT_TRUE(predict);
  EXPECT_EQ(0, predict->max_candidates());
  EXPECT_EQ(0, predict->max_iterations());
  ASSERT_TRUE(predict->Predict(History({{"phrase", "乙"}}), "乙"));
  EXPECT_EQ("共享静态词", predict->candidates(0));
  EXPECT_FALSE(std::filesystem::exists(root / "user" / "predict.userdb"));
  EXPECT_FALSE(std::filesystem::exists(root / "user" / "predict_rule.db"));
}

TEST_F(PredictContextTest, UserdbConfigurationAutomaticallyEnablesLearning) {
  const path root{db_path_.string() + ".resources"};
  ScopedPathCleaner cleanup(root);
  ScopedPredictPaths paths(root);
  auto* config = engine_->schema()->config();
  config->SetString("predictor/db", "custom.userdb");
  config->SetString("predictor/fallback_db", "");
  PredictEngineComponent factory;
  an<PredictEngine> predict(factory.Create(Ticket(engine_.get())));
  ASSERT_TRUE(predict);
  predict->UpdatePredict("钥匙", "学习词", false);
  ASSERT_TRUE(predict->Predict(History({{"phrase", "钥匙"}}), "钥匙"));
  EXPECT_EQ("学习词", predict->candidates(0));
  EXPECT_TRUE(std::filesystem::is_directory(root / "user" / "custom.userdb"));
}

TEST_F(PredictContextTest, ExplicitPredictdbKeepsLegacyDualDatabaseConfig) {
  const path root{db_path_.string() + ".resources"};
  ScopedPathCleaner cleanup(root);
  ScopedPredictPaths paths(root);
  LegacyPredictDb builder(root / "user" / "old-name.db");
  predict_legacy::RawData data;
  data["乙"] = {{"静态后备词", 1.0}};
  ASSERT_TRUE(builder.Build(data));
  ASSERT_TRUE(builder.Save());
  builder.Close();
  auto* config = engine_->schema()->config();
  config->SetString("predictor/predictdb", "explicit.userdb");
  config->SetString("predictor/db", "old-name.db");
  PredictEngineComponent factory;
  an<PredictEngine> predict(factory.Create(Ticket(engine_.get())));
  ASSERT_TRUE(predict);
  ASSERT_TRUE(predict->Predict(History({{"phrase", "乙"}}), "乙"));
  EXPECT_EQ("静态后备词", predict->candidates(0));
  predict->UpdatePredict("学习键", "学习词", false);
  ASSERT_TRUE(predict->Predict(History({{"phrase", "学习键"}}), "学习键"));
  EXPECT_EQ("学习词", predict->candidates(0));
  EXPECT_TRUE(std::filesystem::is_directory(root / "user" / "explicit.userdb"));
}

TEST_F(PredictContextTest, MissingStaticDatabaseDoesNotCreateLearningStores) {
  const path root{db_path_.string() + ".resources"};
  ScopedPathCleaner cleanup(root);
  ScopedPredictPaths paths(root);
  engine_->schema()->config()->SetString("predictor/db", "missing.db");
  PredictEngineComponent factory;
  EXPECT_EQ(nullptr, factory.Create(Ticket(engine_.get())));
  EXPECT_FALSE(std::filesystem::exists(root / "user" / "predict.userdb"));
  EXPECT_FALSE(std::filesystem::exists(root / "user" / "predict_rule.db"));
}

TEST(RimePredictTest, CalendarUsesSpecificHolidayTagsAndRecurringFixedDates) {
  const path rule_path{"predict_calendar_specific.rules"};
  ScopedPathCleaner cleaner(rule_path);
  RuleTriggerEngineForTest rules;
  ASSERT_TRUE(rules.LoadFromDB(rule_path));
  auto words = rules.MatchAt("今天是", "general", 2027, 1, 1);
  EXPECT_NE(words.end(), std::find(words.begin(), words.end(), "元旦"));
  EXPECT_EQ(words.end(), std::find(words.begin(), words.end(), "五一"));
  words = rules.MatchAt("今天是", "general", 2026, 12, 22);
  EXPECT_NE(words.end(), std::find(words.begin(), words.end(), "冬至"));
  EXPECT_EQ(words.end(), std::find(words.begin(), words.end(), "清明节"));
}

TEST(RimePredictTest, CalendarAcceptsAnnualDatesAndCanDisableBuiltins) {
  const path calendar_path{"predict_annual_calendar.yaml"};
  ScopedPathCleaner cleaner(calendar_path);
  {
    std::ofstream out(calendar_path.string());
    out << "solar_terms:\n  '2026-12-22': 年度节气\n"
           "recurring_holidays:\n  '12-05': [每年标签]\n"
           "holidays:\n  '2026-02-31': [无效标签]\n";
  }
  RuleTriggerEngineForTest rules;
  Config config;
  std::istringstream config_stream(
      "predictor:\n"
      "  predict_trigger_rules:\n"
      "    enable_builtin_rules: false\n"
      "    inherit_calendar: false\n"
      "    calendar_data: predict_annual_calendar.yaml\n"
      "    rules:\n"
      "      - trigger: 测试\n        tag: 年度节气\n        candidates: "
      "[年度正确]\n"
      "      - trigger: 测试\n        tag: 每年标签\n        candidates: "
      "[每年正确]\n"
      "      - trigger: 测试\n        tag: 无效标签\n        candidates: "
      "[错误]\n");
  ASSERT_TRUE(config.LoadFromStream(config_stream));
  rules.LoadFromConfig(&config);
  ASSERT_TRUE(rules.LoadCalendar(calendar_path));
  EXPECT_EQ(vector<string>({"年度正确"}),
            rules.MatchAt("测试", "general", 2026, 12, 22));
  EXPECT_EQ(vector<string>({"每年正确"}),
            rules.MatchAt("测试", "general", 2027, 12, 5));
  EXPECT_TRUE(rules.MatchAt("今天是", "general", 2027, 1, 1).empty());
}

TEST(RimePredictTest,
     HolidayTemplateRequiresCalendarTagAndInvalidRangeFailsClosed) {
  RuleTriggerEngineForTest rules;
  Config config;
  std::istringstream config_stream(
      "predictor:\n  predict_trigger_rules:\n    inherit_calendar: false\n"
      "    rules:\n      - template: holiday_greeting\n"
      "        holidays: [测试节日]\n        trigger: 节日测试\n");
  ASSERT_TRUE(config.LoadFromStream(config_stream));
  rules.LoadFromConfig(&config);
  EXPECT_TRUE(rules.MatchAt("节日测试", "general", 2026, 12, 5).empty());
  TriggerRule malformed;
  malformed.trigger = "测试";
  malformed.month_day_start = "02-31";
  malformed.month_day_end = "12-31";
  std::tm date = {};
  EXPECT_FALSE(rules.MatchRule(malformed, "测试", "general", {}, date));
  malformed.month_day_start = "01-01x";
  EXPECT_FALSE(rules.MatchRule(malformed, "测试", "general", {}, date));
  malformed.month_day_start = "01-01";
  malformed.month_day_end.clear();
  EXPECT_FALSE(rules.MatchRule(malformed, "测试", "general", {}, date));
}

namespace {
class CalendarRulesForTest : public RuleTriggerEngine {
 public:
  CalendarRulesForTest(int year, int month, int day) {
    SetDate(year, month, day);
  }

  void SetDate(int year, int month, int day) {
    date_ = {};
    date_.tm_year = year - 1900;
    date_.tm_mon = month - 1;
    date_.tm_mday = day;
    date_.tm_hour = 12;
    date_.tm_isdst = -1;
    std::mktime(&date_);
  }

 protected:
  std::tm LocalTime() const override { return date_; }

 private:
  std::tm date_ = {};
};
}  // namespace

TEST(RimePredictTest, CalendarPredictionCoversEveryWeekdayWithoutPhraseRules) {
  CalendarRulesForTest rules(2026, 12, 6);
  const vector<string> weekdays = {"星期日", "星期一", "星期二", "星期三",
                                   "星期四", "星期五", "星期六"};
  for (size_t i = 0; i < weekdays.size(); ++i) {
    rules.SetDate(2026, 12, 6 + i);
    vector<string> expected{weekdays[i]};
    if (i == 1)
      expected.push_back("大雪");
    EXPECT_EQ(expected, rules.MatchCalendar("今天是")) << i;
  }
  EXPECT_TRUE(rules.MatchCalendar("今天").empty());
  EXPECT_TRUE(rules.MatchCalendar("昨天是").empty());
  EXPECT_TRUE(rules.MatchCalendar("不是今天是").empty());
}

TEST(RimePredictTest, CalendarDataDirectlySuppliesNamesAndAnnualOverrides) {
  const path root{"predict_direct_calendar_test"};
  ScopedPathCleaner cleaner(root);
  ScopedPredictPaths paths(root);
  {
    std::ofstream calendar((root / "user" / "calendar.yaml").string());
    calendar << "solar_terms:\n"
                "  '12-07': 大雪\n"
                "  '2026-12-07': 年度节气\n"
                "  '12-08': 月日节气\n"
                "  '2026-12-08': ''\n"
                "  '02-31': 非法节气\n"
                "  '2026-02-31': 非法节气\n"
                "holidays:\n"
                "  '2026-12-07': [年度节日, 每年节日, 年度节日, '']\n"
                "recurring_holidays:\n"
                "  '12-07': [每年节日]\n";
  }
  Config config;
  std::istringstream input(
      "predictor:\n  predict_trigger_rules:\n"
      "    enable_builtin_rules: false\n    inherit_calendar: false\n"
      "    calendar_data: calendar.yaml\n");
  ASSERT_TRUE(config.LoadFromStream(input));
  CalendarRulesForTest rules(2026, 12, 7);
  rules.LoadFromConfig(&config);
  EXPECT_EQ((vector<string>{"星期一", "年度节气", "每年节日", "年度节日"}),
            rules.MatchCalendar("今天是"));
  rules.SetDate(2026, 12, 8);
  EXPECT_EQ((vector<string>{"星期二"}), rules.MatchCalendar("今天是"));
  rules.SetDate(2027, 12, 7);
  EXPECT_EQ((vector<string>{"星期二", "大雪", "每年节日"}),
            rules.MatchCalendar("今天是"));
  rules.SetDate(2026, 3, 3);
  EXPECT_EQ((vector<string>{"星期二"}), rules.MatchCalendar("今天是"));
}

TEST(RimePredictTest, CalendarPredictionHasAnIndependentOptOut) {
  CalendarRulesForTest rules(2026, 12, 7);
  Config config;
  std::istringstream input(
      "predictor:\n  predict_trigger_rules:\n"
      "    enable_builtin_rules: false\n");
  ASSERT_TRUE(config.LoadFromStream(input));
  rules.LoadFromConfig(&config);
  EXPECT_EQ((vector<string>{"星期一", "大雪"}), rules.MatchCalendar("今天是"));
  ASSERT_TRUE(config.SetBool(
      "predictor/predict_trigger_rules/enable_calendar_prediction", false));
  rules.LoadFromConfig(&config);
  EXPECT_TRUE(rules.MatchCalendar("今天是").empty());
}

TEST_F(PredictContextTest,
       CalendarAnswerIgnoresStaleLearningRulesFallbackAndDeletions) {
  const uint64_t now = std::time(nullptr);
  Seed("今天是", {{"星期天", 1, 100, 1, now}, {"冬至", 1, 99, 1, now}});
  Seed("__scene__:office|今天是", {{"星期五", 1, 100, 1, now}});
  Seed("__scene__:general|今天是", {{"星期一", 0, -1, 0, now}});
  const path fallback_path{db_path_.string() + ".fallback"};
  ScopedPathCleaner cleanup(fallback_path);
  predict_legacy::RawData data;
  data["今天是"] = {{"星期六", 1.0}, {"清明节", 0.9}};
  LegacyPredictDb builder(fallback_path);
  ASSERT_TRUE(builder.Build(data));
  ASSERT_TRUE(builder.Save());
  builder.Close();
  auto fallback = New<LegacyPredictDb>(fallback_path);
  ASSERT_TRUE(fallback->Load());
  auto rules = New<CalendarRulesForTest>(2026, 12, 7);
  Config config;
  std::istringstream input(
      "predict_trigger_rules:\n  - trigger: 今天是\n"
      "    candidates: [星期四, 立春]\n");
  ASSERT_TRUE(config.LoadFromStream(input));
  rules->LoadFromConfig(&config);
  for (auto priority : {UserRulePriority::High, UserRulePriority::Auto,
                        UserRulePriority::Low}) {
    auto predict = Open(2, rules, priority, 7200, fallback);
    auto* ctx = History({{"phrase", "今天是"}});
    ctx->set_property("client_app", "lark");
    rules->SetDate(2026, 12, 7);
    ASSERT_TRUE(predict->Predict(ctx, "今天是"));
    EXPECT_EQ((vector<string>{"星期一", "大雪"}), Words(predict));
    rules->SetDate(2026, 12, 8);
    ASSERT_TRUE(predict->Predict(ctx, "今天是"));
    EXPECT_EQ((vector<string>{"星期二"}), Words(predict));
  }
}

TEST_F(PredictContextTest, CalendarTriggerCanSpanContinuousCommits) {
  const uint64_t now = std::time(nullptr);
  Seed("是", {{"普通后续", 1, 1, 1, now}});
  auto rules = New<CalendarRulesForTest>(2026, 12, 7);
  auto* ctx = History({{"phrase", "今天"}, {"phrase", "是"}});
  auto predict = Open(2, rules);
  ASSERT_TRUE(predict->Predict(ctx, "是"));
  EXPECT_EQ((vector<string>{"星期一", "大雪"}), Words(predict));
  auto single_commit = Open(1, rules);
  ASSERT_TRUE(single_commit->Predict(ctx, "是"));
  EXPECT_EQ((vector<string>{"普通后续"}), Words(single_commit));
}

namespace {
class ScopedUserDbComponent : public UserDb::Component {
 public:
  explicit ScopedUserDbComponent(path root) : root_(std::move(root)) {}
  Db* Create(const string& name) override {
    return new UserDbWrapper<LevelDb>(root_ / path(name + ".userdb"), name);
  }
  string extension() const override { return ".userdb"; }

 private:
  path root_;
};

class ScopedUserDictManager : public UserDictManager {
 public:
  ScopedUserDictManager(Deployer* deployer, UserDb::Component* component)
      : UserDictManager(deployer) {
    user_db_component_ = component;
  }
};
}  // namespace

TEST(RimePredictTest, OrdinaryUserDictionaryManagerRejectsPredictionOwnership) {
  const path root{"predict_ownership_test"};
  ScopedPathCleaner cleaner(root);
  ASSERT_TRUE(std::filesystem::create_directories(root));
  Deployer deployer;
  deployer.user_data_dir = root;
  deployer.sync_dir = root / path("sync");
  deployer.user_id = "test-device";
  ScopedUserDbComponent component(root);
  {
    the<Db> ordinary(component.Create("normal"));
    ASSERT_TRUE(ordinary->Open());
    ASSERT_TRUE(ordinary->Update("ni \t你", "c=1 d=1 t=1"));
  }
  {
    PredictDb predictions(root / path("predict.userdb"));
    ASSERT_TRUE(predictions.valid());
    predictions.UpdatePredict("查询", "候选");
  }
  ScopedUserDictManager manager(&deployer, &component);
  UserDictList names;
  manager.GetUserDictList(&names);
  EXPECT_EQ(vector<string>({"normal"}), names);
  ASSERT_TRUE(manager.Backup("normal"));
  EXPECT_FALSE(manager.Backup("predict"));
  const path legacy = root / path("legacy.userdb.txt");
  {
    std::ofstream out(legacy.string());
    out << "# Rime user dictionary\n#@/db_name\tpredict\n"
           "#@/db_type\tuserdb\n#@/user_id\tother-device\n"
           "查询\t错误导入\tc=1 d=1 t=1\n";
  }
  EXPECT_FALSE(manager.Restore(legacy));
  ASSERT_TRUE(manager.SynchronizeAll());
  EXPECT_TRUE(std::filesystem::exists(deployer.user_data_sync_dir() /
                                      path("normal.userdb.txt")));
  EXPECT_FALSE(std::filesystem::exists(deployer.user_data_sync_dir() /
                                       path("predict.userdb.txt")));
}
