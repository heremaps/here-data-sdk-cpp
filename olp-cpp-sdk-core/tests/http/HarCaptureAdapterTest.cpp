/*
 * Copyright (C) 2026 HERE Europe B.V.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *
 * SPDX-License-Identifier: Apache-2.0
 * License-Filename: LICENSE
 */

#include <gtest/gtest.h>

#include <cstdio>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <boost/json/parse.hpp>
#include <boost/json/value.hpp>

#include <olp/core/http/adapters/HarCaptureAdapter.h>
#include <olp/core/utils/Dir.h>

namespace {

using olp::http::Diagnostics;
using olp::http::HarCaptureAdapter;
using olp::http::Network;
using olp::http::NetworkRequest;
using olp::http::NetworkResponse;
using olp::http::RequestId;
using olp::http::SendOutcome;

// Answers every request synchronously with a preconfigured response.
class FakeNetwork : public Network {
 public:
  SendOutcome Send(NetworkRequest request, Payload, Callback callback,
                   HeaderCallback header_callback, DataCallback) override {
    sent_requests.push_back(request);
    for (const auto& header : response_headers) {
      header_callback(header.first, header.second);
    }
    callback(response);
    return SendOutcome(next_request_id);
  }

  void Cancel(RequestId id) override { cancelled_ids.push_back(id); }

  NetworkResponse response;
  std::vector<std::pair<std::string, std::string>> response_headers;
  std::vector<NetworkRequest> sent_requests;
  std::vector<RequestId> cancelled_ids;
  RequestId next_request_id{42};
};

class HarCaptureAdapterTest : public ::testing::Test {
 protected:
  void SetUp() override {
    stub_ = std::make_shared<FakeNetwork>();
    har_path_ =
        olp::utils::Dir::TempDirectory() + "/har_capture_adapter_" +
        ::testing::UnitTest::GetInstance()->current_test_info()->name() +
        ".har";
    std::remove(har_path_.c_str());
  }

  void TearDown() override { std::remove(har_path_.c_str()); }

  static void IgnoreHeader(const std::string&, const std::string&) {}

  boost::json::object ReadHarLog() {
    std::ifstream file(har_path_);
    std::stringstream buffer;
    buffer << file.rdbuf();
    auto value = boost::json::parse(buffer.str());
    return value.as_object().at("log").as_object();
  }

  std::shared_ptr<FakeNetwork> stub_;
  std::string har_path_;
};

TEST_F(HarCaptureAdapterTest, ForwardsSendAndReturnsUnderlyingOutcome) {
  stub_->response = NetworkResponse().WithStatus(200);
  HarCaptureAdapter adapter(stub_, har_path_);

  NetworkResponse received;
  bool callback_called = false;
  const auto outcome =
      adapter.Send(NetworkRequest("https://example.com/a"), nullptr,
                   [&](NetworkResponse response) {
                     callback_called = true;
                     received = std::move(response);
                   },
                   IgnoreHeader, nullptr);

  ASSERT_EQ(stub_->sent_requests.size(), 1u);
  EXPECT_EQ(stub_->sent_requests[0].GetUrl(), "https://example.com/a");
  EXPECT_EQ(outcome.GetRequestId(), stub_->next_request_id);
  EXPECT_TRUE(callback_called);
  EXPECT_EQ(received.GetStatus(), 200);
}

TEST_F(HarCaptureAdapterTest, ForwardsRequestAndResponseHeaders) {
  stub_->response = NetworkResponse().WithStatus(200);
  stub_->response_headers = {{"Content-Type", "application/json"},
                             {"X-Request-Id", "abc-123"}};
  HarCaptureAdapter adapter(stub_, har_path_);

  std::vector<std::pair<std::string, std::string>> received_headers;
  adapter.Send(NetworkRequest("https://example.com/headers")
                   .WithHeader("Accept", "application/json")
                   .WithHeader("X-Custom", "value"),
               nullptr, [](NetworkResponse) {},
               [&](std::string key, std::string value) {
                 received_headers.emplace_back(std::move(key),
                                               std::move(value));
               },
               nullptr);

  // Request headers must reach the underlying network unchanged.
  ASSERT_EQ(stub_->sent_requests.size(), 1u);
  const auto& sent_headers = stub_->sent_requests[0].GetHeaders();
  ASSERT_EQ(sent_headers.size(), 2u);
  EXPECT_EQ(sent_headers[0].first, "Accept");
  EXPECT_EQ(sent_headers[0].second, "application/json");
  EXPECT_EQ(sent_headers[1].first, "X-Custom");
  EXPECT_EQ(sent_headers[1].second, "value");

  // Response headers must reach the caller's header callback unchanged.
  EXPECT_EQ(received_headers, stub_->response_headers);
}

TEST_F(HarCaptureAdapterTest, ForwardsCancel) {
  HarCaptureAdapter adapter(stub_, har_path_);

  adapter.Cancel(7);

  ASSERT_EQ(stub_->cancelled_ids.size(), 1u);
  EXPECT_EQ(stub_->cancelled_ids[0], 7u);
}

TEST_F(HarCaptureAdapterTest, WritesHarFileOnDestruction) {
  stub_->response = NetworkResponse()
                        .WithStatus(201)
                        .WithBytesUploaded(10)
                        .WithBytesDownloaded(20);
  stub_->response_headers = {{"Content-Type", "application/json"}};

  {
    HarCaptureAdapter adapter(stub_, har_path_);
    adapter.Send(NetworkRequest("https://example.com/items")
                     .WithVerb(NetworkRequest::HttpVerb::POST)
                     .WithHeader("Accept", "application/json"),
                 nullptr, [](NetworkResponse) {}, IgnoreHeader, nullptr);

    // Nothing is written until the adapter is destroyed.
    std::ifstream before(har_path_);
    EXPECT_FALSE(before.is_open());
  }

  const auto log = ReadHarLog();
  EXPECT_EQ(log.at("version").as_string(), "1.2");
  EXPECT_EQ(log.at("creator").as_object().at("name").as_string(), "DataSDK");

  const auto& entries = log.at("entries").as_array();
  ASSERT_EQ(entries.size(), 1u);

  const auto& entry = entries[0].as_object();
  const auto& request = entry.at("request").as_object();
  EXPECT_EQ(request.at("method").as_string(), "POST");
  EXPECT_EQ(request.at("url").as_string(), "https://example.com/items");
  ASSERT_EQ(request.at("headers").as_array().size(), 1u);
  const auto& request_header = request.at("headers").as_array()[0].as_object();
  EXPECT_EQ(request_header.at("name").as_string(), "Accept");
  EXPECT_EQ(request_header.at("value").as_string(), "application/json");

  const auto& response = entry.at("response").as_object();
  EXPECT_EQ(response.at("status").to_number<int>(), 201);
  EXPECT_EQ(response.at("_transferSize").to_number<int>(), 30);
  ASSERT_EQ(response.at("headers").as_array().size(), 1u);
  const auto& response_header =
      response.at("headers").as_array()[0].as_object();
  EXPECT_EQ(response_header.at("name").as_string(), "Content-Type");
  EXPECT_EQ(response_header.at("value").as_string(), "application/json");
}

TEST_F(HarCaptureAdapterTest, RecordsRequestsInOrder) {
  {
    HarCaptureAdapter adapter(stub_, har_path_);

    stub_->response = NetworkResponse().WithStatus(200);
    adapter.Send(NetworkRequest("https://example.com/first"), nullptr,
                 [](NetworkResponse) {}, IgnoreHeader, nullptr);
    adapter.Send(NetworkRequest("https://example.com/second"), nullptr,
                 [](NetworkResponse) {}, IgnoreHeader, nullptr);
  }

  const auto log = ReadHarLog();
  const auto& entries = log.at("entries").as_array();
  ASSERT_EQ(entries.size(), 2u);
  EXPECT_EQ(
      entries[0].as_object().at("request").as_object().at("url").as_string(),
      "https://example.com/first");
  EXPECT_EQ(
      entries[1].as_object().at("request").as_object().at("url").as_string(),
      "https://example.com/second");
}

TEST_F(HarCaptureAdapterTest, WritesEmptyEntriesWhenNoRequestsSent) {
  { HarCaptureAdapter adapter(stub_, har_path_); }

  const auto log = ReadHarLog();
  EXPECT_TRUE(log.at("entries").as_array().empty());
}

TEST_F(HarCaptureAdapterTest, WorksWithoutHeaderCallback) {
  stub_->response = NetworkResponse().WithStatus(200);
  stub_->response_headers = {{"Content-Type", "application/json"}};

  bool callback_called = false;
  {
    HarCaptureAdapter adapter(stub_, har_path_);
    adapter.Send(NetworkRequest("https://example.com/no-header-callback"),
                 nullptr, [&](NetworkResponse) { callback_called = true; },
                 nullptr, nullptr);
  }

  EXPECT_TRUE(callback_called);
  const auto log = ReadHarLog();
  const auto& entry = log.at("entries").as_array()[0].as_object();
  const auto& response_headers =
      entry.at("response").as_object().at("headers").as_array();
  ASSERT_EQ(response_headers.size(), 1u);
  EXPECT_EQ(response_headers[0].as_object().at("value").as_string(),
            "application/json");
}

TEST_F(HarCaptureAdapterTest, UsesTotalDiagnosticsTimingAsEntryTime) {
  Diagnostics diagnostics;
  diagnostics.timings[Diagnostics::Total] = Diagnostics::MicroSeconds(1500);
  diagnostics.available_timings.set(Diagnostics::Total);
  stub_->response =
      NetworkResponse().WithStatus(200).WithDiagnostics(diagnostics);

  {
    HarCaptureAdapter adapter(stub_, har_path_);
    adapter.Send(NetworkRequest("https://example.com/timed"), nullptr,
                 [](NetworkResponse) {}, IgnoreHeader, nullptr);
  }

  const auto log = ReadHarLog();
  const auto& entry = log.at("entries").as_array()[0].as_object();
  EXPECT_DOUBLE_EQ(entry.at("time").to_number<double>(), 1.5);
}

}  // namespace
