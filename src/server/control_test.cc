#include "src/server/router.h"
#include "src/plugin/schema.h"
#include <gtest/gtest.h>
namespace illuminator::server {
namespace {
class TestView : public control::View {
   public:
    Json value = {
        {"plugins", Json::array()},
        {"instances", Json::array()},
        {"features",
         Json::array(
             {{{"id", "cpu"},
               {"state", "disabled"},
               {"config", {{"interval_ms", 1000}}},
               {"revision", 3},
               {"available", true},
               {"availability", {{"can_enable", true}}},
               {"config_schema",
                {{"type", "object"},
                 {"properties",
                  {{"interval_ms", {{"type", "integer"}, {"minimum", 100}}}}},
                 {"additionalProperties", false}}}}})}};
    Json snapshot() const override { return value; }
    Json metrics(const control::MetricQuery&) const override {
        return {{"series", Json::array()}};
    }
};
TEST(Control, FeatureStatusCodesAndRevision) {
    TestView v;
    Commands c;
    Router r(v, c);
    EXPECT_EQ(r.handle({"POST", "/api/v1/features/no:enable", "{}", {}}).status,
              404);
    EXPECT_EQ(r.handle({"POST",
                        "/api/v1/features/cpu:enable",
                        "{\"config\":{\"interval_ms\":1}}",
                        {}})
                  .status,
              422);
    EXPECT_EQ(r.handle({"PATCH", "/api/v1/features/cpu", "{\"config\":{}}", {}})
                  .status,
              409);
    auto stale = r.handle({"PATCH",
                           "/api/v1/features/cpu",
                           "{\"config\":{},\"revision\":2}",
                           {{"if-match", "\"rev-2\""}}});
    EXPECT_EQ(stale.status, 412);
    EXPECT_TRUE(stale.body.contains("diff"));
    auto accepted = r.handle({"POST", "/api/v1/features/cpu:enable", "{}", {}});
    EXPECT_EQ(accepted.status, 202);
    EXPECT_EQ(accepted.headers["X-Instance-Id"], "cpu");
    EXPECT_EQ(
        r.handle({"POST", "/api/v1/features/cpu:disable", "{}", {}}).status,
        409);
    auto op = c.take();
    ASSERT_TRUE(op);
    c.finish(*op);
    v.value["features"][0]["state"] = "enabled";
    auto enabled = r.handle({"POST", "/api/v1/features/cpu:enable", "{}", {}});
    EXPECT_EQ(enabled.status, 200);
    EXPECT_FALSE(enabled.headers.count("Location"));
}
TEST(Control, ReplayPrecedesSnapshotAndTargetValidation) {
    TestView v;
    Commands c;
    Router r(v, c);
    Request req{"POST",
                "/api/v1/features/cpu:enable",
                "{}",
                {{"idempotency-key", "key"}}};
    auto first = r.handle(req), second = r.handle(req);
    EXPECT_EQ(first.status, 202);
    EXPECT_EQ(second.status, 200);
    EXPECT_EQ(first.body["id"], second.body["id"]);
    req.body = "{\"config\":{}}";
    EXPECT_EQ(r.handle(req).status, 409);
}
TEST(Control, ValidatorSubset) {
    std::vector<plugin::Error> e;
    auto schema = Json::parse(
        R"({"type":"object","required":["n"],"additionalProperties":false,"properties":{"n":{"type":"integer","minimum":2,"maximum":10,"multipleOf":2},"s":{"type":"string","minLength":1,"maxLength":4,"pattern":"^[a-z]+$"},"a":{"type":"array","minItems":1,"maxItems":2,"items":{"oneOf":[{"const":"x"},{"enum":["y"]}]}}}})");
    EXPECT_TRUE(plugin::validate_config(
        schema, {{"n", 4}, {"s", "abc"}, {"a", {"x", "y"}}}, &e));
    EXPECT_FALSE(plugin::validate_config(
        schema, {{"n", 3}, {"s", "!"}, {"extra", 0}}, &e));
    EXPECT_GE(e.size(), 3u);
    EXPECT_FALSE(plugin::validate_config(Json{{"allOf", Json::array()}},
                                         Json::object(), &e));
}
}  // namespace
}  // namespace illuminator::server
namespace illuminator::server {
TEST(Control, ExplicitPluginVersionAndPriorityValidation) {
    TestView v;
    v.value["plugins"] = Json::array({{{"id", "cpu"},
                                       {"version", "1.0.0"},
                                       {"state", "available"},
                                       {"path", "one"}},
                                      {{"id", "cpu"},
                                       {"version", "2.0.0"},
                                       {"state", "available"},
                                       {"path", "two"}}});
    Commands c;
    Router r(v, c);
    auto selected =
        r.handle({"GET", "/api/v1/plugins/cpu?version=1.0.0", "", {}});
    ASSERT_EQ(selected.status, 200);
    EXPECT_EQ(selected.body["version"], "1.0.0");
    EXPECT_EQ(
        r.handle({"GET", "/api/v1/plugins/cpu?version=missing", "", {}}).status,
        404);
    EXPECT_EQ(r.handle({"POST",
                        "/api/v1/instances",
                        R"({"plugin_id":"cpu","priority":"invalid"})",
                        {}})
                  .status,
              400);
    auto created = r.handle(
        {"POST",
         "/api/v1/instances",
         R"({"plugin_id":"cpu","version":"1.0.0","priority":"background"})",
         {}});
    ASSERT_EQ(created.status, 202);
    auto work = c.take();
    ASSERT_TRUE(work);
    EXPECT_EQ(work->version, "1.0.0");
    EXPECT_EQ(work->priority, 3);
}
}  // namespace illuminator::server
