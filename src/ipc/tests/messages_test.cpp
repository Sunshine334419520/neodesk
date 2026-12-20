#include <gtest/gtest.h>

#include "ipc/messages.h"

namespace {

using namespace neodesk::ipc;

TEST(IpcMessagesTest, HelloRoundTripAndValidation) {
  HelloPayload hello;
  hello.protocol_version = 1;
  hello.client = "neodesk-ui";
  hello.pid = 4242;
  hello.token = "secret-token";
  auto parsed = ParseHelloPayload(ToJson(hello));
  ASSERT_TRUE(parsed.has_value());
  EXPECT_EQ(parsed->client, "neodesk-ui");
  EXPECT_EQ(parsed->pid, 4242u);
  EXPECT_EQ(parsed->token, "secret-token");

  EXPECT_EQ(ParseHelloPayload(nlohmann::json::array()).error().code,
            ErrorCode::InvalidMessage);
  EXPECT_EQ(ParseHelloPayload(nlohmann::json{{"protocol_version", 1},
                                             {"client", ""},
                                             {"token", "x"}})
                .error()
                .code,
            ErrorCode::InvalidMessage);
  EXPECT_EQ(ParseHelloPayload(nlohmann::json{{"protocol_version", 1},
                                             {"client", "c"},
                                             {"token", 123}})
                .error()
                .code,
            ErrorCode::InvalidMessage);
  EXPECT_EQ(ParseHelloPayload(nlohmann::json{{"protocol_version", 0},
                                             {"client", "c"},
                                             {"token", "x"}})
                .error()
                .code,
            ErrorCode::InvalidMessage);
}

TEST(IpcMessagesTest, HelloAckRoundTripAndValidation) {
  HelloAckPayload ack;
  ack.protocol_version = 1;
  ack.server = "hostd";
  ack.accepted = true;
  auto parsed = ParseHelloAckPayload(ToJson(ack));
  ASSERT_TRUE(parsed.has_value());
  EXPECT_TRUE(parsed->accepted);
  EXPECT_EQ(parsed->server, "hostd");

  HelloAckPayload reject;
  reject.protocol_version = 1;
  reject.server = "hostd";
  reject.accepted = false;
  reject.error_code = "auth_failed";
  reject.error_message = "bad token";
  auto parsed_reject = ParseHelloAckPayload(ToJson(reject));
  ASSERT_TRUE(parsed_reject.has_value());
  EXPECT_FALSE(parsed_reject->accepted);
  EXPECT_EQ(parsed_reject->error_code, "auth_failed");

  nlohmann::json invalid_reject = ToJson(reject);
  invalid_reject["error_code"] = "";
  EXPECT_EQ(ParseHelloAckPayload(invalid_reject).error().code,
            ErrorCode::InvalidMessage);
}

TEST(IpcMessagesTest, RequestResponseAndEvent) {
  RequestPayload request;
  request.method = "host.status";
  request.params = {{"verbose", true}};
  auto parsed_request = ParseRequestPayload(ToJson(request));
  ASSERT_TRUE(parsed_request.has_value());
  EXPECT_EQ(parsed_request->method, "host.status");
  EXPECT_TRUE(parsed_request->params.at("verbose").get<bool>());
  EXPECT_EQ(ParseRequestPayload(nlohmann::json{{"method", ""}}).error().code,
            ErrorCode::InvalidMessage);

  ResponsePayload ok;
  ok.ok = true;
  ok.result = {{"enabled", true}};
  auto parsed_ok = ParseResponsePayload(ToJson(ok));
  ASSERT_TRUE(parsed_ok.has_value());
  EXPECT_TRUE(parsed_ok->ok);
  EXPECT_TRUE(parsed_ok->result.at("enabled").get<bool>());

  ResponsePayload error;
  error.ok = false;
  error.error_code = "invalid_state";
  error.error_message = "not ready";
  auto parsed_error = ParseResponsePayload(ToJson(error));
  ASSERT_TRUE(parsed_error.has_value());
  EXPECT_FALSE(parsed_error->ok);
  EXPECT_EQ(parsed_error->error_code, "invalid_state");

  nlohmann::json invalid_response = ToJson(error);
  invalid_response["error_code"] = "";
  EXPECT_EQ(ParseResponsePayload(invalid_response).error().code,
            ErrorCode::InvalidMessage);

  EventPayload event;
  event.event = "host.session_state";
  event.params = {{"sessions", 0}};
  auto parsed_event = ParseEventPayload(ToJson(event));
  ASSERT_TRUE(parsed_event.has_value());
  EXPECT_EQ(parsed_event->event, "host.session_state");
  EXPECT_EQ(parsed_event->params.at("sessions").get<int>(), 0);
  EXPECT_EQ(ParseEventPayload(nlohmann::json{{"event", ""}}).error().code,
            ErrorCode::InvalidMessage);
}

}  // namespace
