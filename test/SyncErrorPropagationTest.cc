#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <condition_variable>
#include <chrono>
#include <thread>

#ifdef _WIN32
#include <process.h>
#else
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/resource.h>
#include <unistd.h>
#endif

#include "TosClientImpl.h"
#include "TosClientV2.h"
#include "curl/curl.h"
#include "external/json/json.hpp"
#include "model/object/UploadFileCheckpointV2.h"
#include "spdlog/sinks/ostream_sink.h"
#include "utils/LogUtils.h"
#include "utils/crc64.h"

namespace VolcengineTos {
class TosClientImplTestPeer {
public:
    static void setTransport(TosClientImpl& client, const std::shared_ptr<Transport>& transport) {
        client.transport_ = transport;
    }
    static void allowLocalTestPort(TosClientImpl& client) {
        client.connectWithIP_ = false;
    }
    static Outcome<TosError, std::shared_ptr<TosResponse>> request(TosClientImpl& client,
                                                                   const std::shared_ptr<TosRequest>& request,
                                                                   bool multipleCodes) {
        return multipleCodes ? client.roundTrip(request, std::vector<int>{200, 206}) : client.roundTrip(request, 200);
    }
};
}  // namespace VolcengineTos

using namespace VolcengineTos;

namespace {
constexpr int64_t kPartSize = 5 * 1024 * 1024;

class ScriptedTransport : public Transport {
public:
    std::function<std::shared_ptr<TosResponse>(const std::shared_ptr<TosRequest>&)> handler;
    std::shared_ptr<TosResponse> roundTrip(const std::shared_ptr<TosRequest>& request) override {
        return handler(request);
    }
};

std::shared_ptr<TosResponse> response(int status, const std::string& body = "{}", int curlCode = 0) {
    auto res = std::make_shared<TosResponse>(std::make_shared<std::stringstream>(body));
    res->setStatusCode(status);
    res->setCurlErrCode(curlCode);
    res->setContentLength(6);
    res->setHeaders({{"x-tos-request-id", "request-id"},
                     {"x-tos-id-2", "id-2"},
                     {"x-tos-ec", "header-ec"},
                     {"Content-Length", "6"},
                     {"ETag", "etag"}});
    if (curlCode != 0) {
        res->setStatusMsg("curlCode: " + std::to_string(curlCode) + ", simulated transport failure");
    }
    return res;
}

std::shared_ptr<TosResponse> serverError(int status = 403, const std::string& code = "AccessDenied") {
    return response(status, "{\"Code\":\"" + code +
                                    "\",\"Message\":\"original service message\",\"RequestId\":\"request-id\","
                                    "\"HostId\":\"host-id\",\"EC\":\"service-ec\"}");
}

std::string operation(const std::shared_ptr<TosRequest>& req) {
    if (!req->getFuncName().empty()) {
        return req->getFuncName();
    }
    const auto& queries = req->getQueries();
    if (queries.count("uploads")) {
        return "createMultipartUpload";
    }
    if (queries.count("partNumber")) {
        return MapUtils::findValueByKeyIgnoreCase(req->getHeaders(), HEADER_COPY_SOURCE).empty() ? "uploadPart"
                                                                                                 : "uploadPartCopy";
    }
    if (queries.count("uploadId")) {
        return req->getMethod() == http::MethodDelete ? "abortMultipartUpload" : "completeMultipartUpload";
    }
    return req->getMethod() == http::MethodGet ? "getObject" : "headObject";
}

void expectSameError(const TosError& expected, const TosError& actual, bool sameMessage = true) {
    EXPECT_EQ(expected.getCurlErrCode(), actual.getCurlErrCode());
    EXPECT_EQ(expected.getStatusCode(), actual.getStatusCode());
    EXPECT_EQ(expected.getCode(), actual.getCode());
    if (sameMessage) {
        EXPECT_EQ(expected.getMessage(), actual.getMessage());
    }
    EXPECT_EQ(expected.isClientError(), actual.isClientError());
    EXPECT_EQ(expected.IsTosHandlerError(), actual.IsTosHandlerError());
    EXPECT_EQ(expected.getRequestId(), actual.getRequestId());
    EXPECT_EQ(expected.getHostId(), actual.getHostId());
    EXPECT_EQ(expected.getRequestUrl(), actual.getRequestUrl());
    EXPECT_EQ(expected.getEc(), actual.getEc());
    EXPECT_EQ(expected.getResource(), actual.getResource());
    EXPECT_EQ(expected.getCondition(), actual.getCondition());
    EXPECT_EQ(expected.getRequestInfo().getRequestId(), actual.getRequestInfo().getRequestId());
    EXPECT_EQ(expected.getRequestInfo().getId2(), actual.getRequestInfo().getId2());
    EXPECT_EQ(expected.getRequestInfo().getStatusCode(), actual.getRequestInfo().getStatusCode());
    EXPECT_EQ(expected.getRequestInfo().getHeaders(), actual.getRequestInfo().getHeaders());
}

class SyncErrorPropagationTest : public ::testing::Test {
protected:
    std::shared_ptr<ScriptedTransport> transport = std::make_shared<ScriptedTransport>();
    std::unique_ptr<TosClientImpl> client;
    std::string path;
    std::string failingMethod;
    int failureStatus = 403;
    int failureCurlCode = 0;
    std::string failureCode = "AccessDenied";
    std::atomic<int> abortCalls{0};
    std::atomic<int> partCalls{0};
    bool failCleanup = false;
    std::shared_ptr<CancelHook> cancelOnPart;

    static void SetUpTestCase() {
        InitializeClient();
    }
    static void TearDownTestCase() {
        CloseClient();
    }

    void SetUp() override {
#ifdef _WIN32
        const auto pid = _getpid();
        const char* temp = std::getenv("TEMP");
        path = std::string(temp ? temp : ".") + "/tos-error-propagation-" + std::to_string(pid);
#else
        path = "/tmp/tos-error-propagation-" + std::to_string(getpid());
#endif
        {
            std::ofstream file(path, std::ios::binary);
            file << "abcdef";
        }
        ClientConfig config;
        config.maxRetryCount = 0;
        config.enableCRC = false;
        client.reset(
                new TosClientImpl("https://unit-test.invalid", "cn-beijing", StaticCredentials("ak", "sk"), config));
        TosClientImplTestPeer::setTransport(*client, transport);
        transport->handler = [this](const std::shared_ptr<TosRequest>& req) {
            const auto method = operation(req);
            if (method == "abortMultipartUpload") {
                ++abortCalls;
                return failCleanup ? serverError(500, "CleanupFailed") : response(204);
            }
            if (method == "uploadPart" || method == "uploadPartCopy" || method == "getObject") {
                ++partCalls;
                if (cancelOnPart) {
                    cancelOnPart->Cancel(false);
                }
            }
            if (!failingMethod.empty() && method == failingMethod) {
                return failureCurlCode != 0 ? response(failureStatus, "", failureCurlCode)
                                            : serverError(failureStatus, failureCode);
            }
            if (method == "createMultipartUpload") {
                return response(200, "{\"UploadId\":\"upload-id\",\"Bucket\":\"test-bucket\",\"Key\":\"key\"}");
            }
            if (method == "getObject") {
                const bool ranged = !MapUtils::findValueByKeyIgnoreCase(req->getHeaders(), "Range").empty();
                return response(ranged ? 206 : 200, "abcdef");
            }
            return response(200, "{\"ETag\":\"etag\",\"Key\":\"key\",\"Bucket\":\"test-bucket\"}");
        };
    }

    void TearDown() override {
        std::remove(path.c_str());
        std::remove((path + ".download").c_str());
        std::remove((path + ".download.temp").c_str());
        std::remove((path + ".upload").c_str());
    }

    UploadFileV2Input uploadInput() {
        UploadFileV2Input input("test-bucket", "key");
        input.setFilePath(path);
        input.setTaskNum(1);
        input.setPartSize(kPartSize);
        input.setEnableCheckpoint(false);
        return input;
    }

    UploadFileInput legacyInput() {
        UploadFileInput input;
        input.setObjectKey("key");
        input.setUploadFilePath(path);
        input.setPartSize(kPartSize);
        input.setTaskNum(1);
        input.setEnableCheckpoint(false);
        return input;
    }

    ResumableCopyObjectInput copyInput() {
        ResumableCopyObjectInput input;
        input.setBucket("test-bucket");
        input.setKey("key");
        input.setSrcBucket("source-bucket");
        input.setSrcKey("source-key");
        input.setPartSize(kPartSize);
        input.setTaskNum(1);
        input.setEnableCheckpoint(false);
        return input;
    }

    DownloadFileInput downloadInput() {
        DownloadFileInput input("test-bucket", "key");
        input.setFilePath(path + ".download");
        input.setPartSize(kPartSize);
        input.setTaskNum(1);
        input.setEnableCheckpoint(false);
        return input;
    }

    TosError expectedError(const std::string& method, const std::string& requestPath) {
        auto req = std::make_shared<TosRequest>();
        req->setFuncName(method);
        req->setMethod(http::MethodPost);
        req->setScheme("https");
        req->setHost("test-bucket.unit-test.invalid");
        req->setPath("/key");
        if (requestPath == "create") {
            req->setSingleQuery("uploads", "");
        } else if (requestPath == "part") {
            req->setSingleQuery("partNumber", "1");
            req->setSingleQuery("uploadId", "upload-id");
        } else if (requestPath == "complete") {
            req->setSingleQuery("uploadId", "upload-id");
        }
        return TosClientImplTestPeer::request(*client, req, false).error();
    }

#if GTEST_HAS_DEATH_TEST && !defined(_WIN32)
    void disableCoreDumps() {
        const rlimit limit = {0, 0};
        setrlimit(RLIMIT_CORE, &limit);
    }

    int workerExceptionResult(const std::string& transfer, bool unknown) {
        disableCoreDumps();
        const auto fallback = transport->handler;
        std::atomic<int> completes{0};
        transport->handler = [&](const std::shared_ptr<TosRequest>& req) {
            const auto method = operation(req);
            if (method == "completeMultipartUpload") {
                ++completes;
            }
            if (method == (transfer == "legacy" ? "uploadPart" : transfer)) {
                if (unknown) {
                    throw 42;
                }
                throw std::runtime_error("injected worker failure");
            }
            return fallback(req);
        };
        TosError error;
        bool success;
        if (transfer == "legacy") {
            const auto result = client->uploadFile("test-bucket", legacyInput(), RequestOptionBuilder());
            success = result.isSuccess();
            error = result.error();
        } else if (transfer == "uploadPart") {
            const auto result = client->uploadFile(uploadInput());
            success = result.isSuccess();
            error = result.error();
        } else if (transfer == "uploadPartCopy") {
            const auto result = client->resumableCopyObject(copyInput());
            success = result.isSuccess();
            error = result.error();
        } else {
            const auto result = client->downloadFile(downloadInput());
            success = result.isSuccess();
            error = result.error();
        }
        const bool ok =
                !success && error.isClientError() && completes == 0 && abortCalls == 0 &&
                error.getMessage().find(unknown ? "unknown exception" : "injected worker failure") != std::string::npos;
        TearDown();
        return ok ? 0 : 1;
    }

    int callbackExceptionResult(bool copy, bool unknown, int status) {
        disableCoreDumps();
        if (status != 0) {
            failingMethod = copy ? "uploadPartCopy" : "uploadPart";
            failureStatus = status;
            failureCode = status == 403 ? "AccessDenied" : "InternalError";
        }
        std::atomic<int> completes{0};
        const auto fallback = transport->handler;
        transport->handler = [&](const std::shared_ptr<TosRequest>& req) {
            if (operation(req) == "completeMultipartUpload") {
                ++completes;
            }
            return fallback(req);
        };
        const auto throwException = [unknown]() {
            if (unknown) {
                throw 42;
            }
            throw std::runtime_error("injected event callback failure");
        };
        TosError error;
        bool success;
        if (copy) {
            auto input = copyInput();
            input.setCopyEventListener({[=](const std::shared_ptr<CopyEvent>& event) {
                if (event->type_ >= 3 && event->type_ <= 5) {
                    throwException();
                }
            }});
            const auto result = client->resumableCopyObject(input);
            success = result.isSuccess();
            error = result.error();
        } else {
            auto input = uploadInput();
            input.setUploadEventListener({[=](const std::shared_ptr<UploadEvent>& event) {
                if (event->type_ >= 3 && event->type_ <= 5) {
                    throwException();
                }
            }});
            const auto result = client->uploadFile(input);
            success = result.isSuccess();
            error = result.error();
        }
        const bool ok =
                !success && completes == 0 &&
                (status != 0
                         ? (!error.isClientError() && error.getCode() == failureCode &&
                            error.getStatusCode() == status && error.getRequestId() == "request-id" &&
                            abortCalls == (status == 403 ? 1 : 0))
                         : (error.isClientError() && abortCalls == 0 &&
                            error.getMessage().find(unknown ? "unknown exception"
                                                            : "injected event callback failure") != std::string::npos));
        TearDown();
        return ok ? 0 : 1;
    }
#endif
};

TEST_F(SyncErrorPropagationTest, BothRoundTripOverloadsPreserveTransportFailures) {
    failingMethod = "probe";
    for (bool multipleCodes : {false, true}) {
        for (int curlCode : {6, 7, 28}) {
            failureCurlCode = curlCode;
            failureStatus = curlCode == 7 ? -1 : -2;
            auto req = std::make_shared<TosRequest>();
            req->setFuncName(failingMethod);
            req->setMethod(http::MethodGet);
            const auto result = TosClientImplTestPeer::request(*client, req, multipleCodes);
            ASSERT_FALSE(result.isSuccess());
            EXPECT_EQ(curlCode, result.error().getCurlErrCode());
            EXPECT_EQ(failureStatus, result.error().getStatusCode());
            EXPECT_TRUE(result.error().isClientError());
        }
    }
}

TEST_F(SyncErrorPropagationTest, UploadInitializationPreservesNetworkAndServiceErrors) {
    failingMethod = "createMultipartUpload";
    for (int curlCode : {6, 7, 0}) {
        failureCurlCode = curlCode;
        failureStatus = curlCode == 0 ? 403 : (curlCode == 7 ? -1 : -2);
        const auto expected = expectedError(failingMethod, "create");
        const auto result = client->uploadFile(uploadInput());
        ASSERT_FALSE(result.isSuccess());
        expectSameError(expected, result.error());
    }
}

TEST_F(SyncErrorPropagationTest, LegacyUploadPreservesInitializationPartAndCompleteErrors) {
    for (const auto& stage :
         std::vector<std::pair<std::string, std::string>>{{"createMultipartUpload", "create"},
                                                          {"uploadPart", "part"},
                                                          {"completeMultipartUpload", "complete"}}) {
        failingMethod = stage.first;
        const auto expected = expectedError(stage.first, stage.second);
        const auto result = client->uploadFile("test-bucket", legacyInput(), RequestOptionBuilder());
        ASSERT_FALSE(result.isSuccess());
        expectSameError(expected, result.error());
    }
}

TEST_F(SyncErrorPropagationTest, UploadPartFailureSurvivesAbortCleanupFailure) {
    failingMethod = "uploadPart";
    failCleanup = true;
    const auto expected = expectedError(failingMethod, "part");
    const auto result = client->uploadFile(uploadInput());
    ASSERT_FALSE(result.isSuccess());
    EXPECT_EQ(1, abortCalls.load());
    expectSameError(expected, result.error());
}

TEST_F(SyncErrorPropagationTest, RetryableUploadPartFailureIsNotReplacedByGenericMessage) {
    failingMethod = "uploadPart";
    failureStatus = -2;
    failureCurlCode = 28;
    const auto expected = expectedError(failingMethod, "part");
    const auto result = client->uploadFile(uploadInput());
    ASSERT_FALSE(result.isSuccess());
    EXPECT_EQ(0, abortCalls.load());
    expectSameError(expected, result.error());
}

TEST_F(SyncErrorPropagationTest, CopyPreservesInitializationPartAndCompleteErrors) {
    for (const auto& stage :
         std::vector<std::pair<std::string, std::string>>{{"createMultipartUpload", "create"},
                                                          {"uploadPartCopy", "part"},
                                                          {"completeMultipartUpload", "complete"}}) {
        SCOPED_TRACE(stage.first);
        failingMethod = stage.first;
        const auto expected = expectedError(stage.first, stage.second);
        const auto result = client->resumableCopyObject(copyInput());
        ASSERT_FALSE(result.isSuccess());
        expectSameError(expected, result.error());
    }
}

TEST_F(SyncErrorPropagationTest, DownloadPreservesPartNetworkAndServiceErrors) {
    failingMethod = "getObject";
    for (int curlCode : {0, 6}) {
        failureCurlCode = curlCode;
        failureStatus = curlCode == 0 ? 403 : -2;
        const auto expected = expectedError(failingMethod, "get");
        const auto result = client->downloadFile(downloadInput());
        ASSERT_FALSE(result.isSuccess());
        expectSameError(expected, result.error());
    }
}

TEST_F(SyncErrorPropagationTest, UserPauseKeepsCancellationSemantics) {
    auto cancel = std::make_shared<MyCancelHook>();
    cancel->Cancel(false);
    auto input = uploadInput();
    input.setCancelHook(cancel);
    const auto result = client->uploadFile(input);
    ASSERT_FALSE(result.isSuccess());
    EXPECT_TRUE(result.error().isClientError());
    EXPECT_EQ("the task is canceled", result.error().getMessage());
    EXPECT_EQ(0, abortCalls.load());
    EXPECT_EQ(0, partCalls.load());
}

TEST_F(SyncErrorPropagationTest, SuccessPathsStillWork) {
    auto upload = client->uploadFile(uploadInput());
    EXPECT_TRUE(upload.isSuccess()) << upload.error().String();
    auto legacy = client->uploadFile("test-bucket", legacyInput(), RequestOptionBuilder());
    EXPECT_TRUE(legacy.isSuccess()) << legacy.error().String();
    auto copy = client->resumableCopyObject(copyInput());
    EXPECT_TRUE(copy.isSuccess()) << copy.error().String();
    auto download = client->downloadFile(downloadInput());
    EXPECT_TRUE(download.isSuccess()) << download.error().String();
    std::ifstream file(path + ".download", std::ios::binary);
    EXPECT_EQ("abcdef", std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()));
}

TEST_F(SyncErrorPropagationTest, LocalValidationRemainsClientError) {
    auto input = uploadInput();
    input.setPartSize(1);
    const auto result = client->uploadFile(input);
    ASSERT_FALSE(result.isSuccess());
    EXPECT_TRUE(result.error().isClientError());
    EXPECT_EQ(0, result.error().getCurlErrCode());
}

TEST_F(SyncErrorPropagationTest, TimeoutSpecialCasePreservesResponseDiagnostics) {
    transport->handler = [](const std::shared_ptr<TosRequest>&) {
        auto res = response(-2, "", 28);
        res->setStatusMsg("operation timeout");
        return res;
    };
    for (bool multipleCodes : {false, true}) {
        const auto result = TosClientImplTestPeer::request(*client, std::make_shared<TosRequest>(), multipleCodes);
        ASSERT_FALSE(result.isSuccess());
        EXPECT_EQ(-2, result.error().getStatusCode());
        EXPECT_EQ(28, result.error().getCurlErrCode());
        EXPECT_EQ("request-id", result.error().getRequestId());
        EXPECT_EQ("operation timeout", result.error().getCode());
        EXPECT_TRUE(result.error().isClientError());
    }
}

TEST_F(SyncErrorPropagationTest, MalformedErrorBodyKeepsRawTextAndHeaderDiagnostics) {
    for (bool multipleCodes : {false, true}) {
        for (int status : {502, 203}) {
            for (const std::string body :
                 {"upstream connection reset", "<html>Bad Gateway</html>", "{\"Code\":", "{}", ""}) {
                SCOPED_TRACE(std::to_string(status) + ": " + body);
                transport->handler = [=](const std::shared_ptr<TosRequest>&) { return response(status, body); };
                auto req = std::make_shared<TosRequest>();
                req->setScheme("https");
                req->setHost("test-bucket.unit-test.invalid");
                req->setPath("/key");
                req->setMethod(http::MethodPost);
                req->setSingleHeader(HEADER_CALLBACK, "callback");
                const auto result = TosClientImplTestPeer::request(*client, req, multipleCodes);
                ASSERT_FALSE(result.isSuccess());
                EXPECT_EQ(body, result.error().getMessage());
                EXPECT_EQ("unable to do serialization", result.error().getCode());
                EXPECT_TRUE(result.error().isClientError());
                EXPECT_EQ(status, result.error().getStatusCode());
                EXPECT_EQ(0, result.error().getCurlErrCode());
                EXPECT_EQ("request-id", result.error().getRequestId());
                EXPECT_EQ("header-ec", result.error().getEc());
                EXPECT_EQ(req->toUrl().toString(), result.error().getRequestUrl());
                EXPECT_EQ("request-id", result.error().getRequestInfo().getRequestId());
                EXPECT_EQ("id-2", result.error().getRequestInfo().getId2());
                EXPECT_EQ(status, result.error().getRequestInfo().getStatusCode());
            }
        }
    }
}

TEST_F(SyncErrorPropagationTest, ServiceErrorWithoutBodyRequestIdUsesHeaderRequestId) {
    transport->handler = [](const std::shared_ptr<TosRequest>&) {
        return response(403, "{\"Code\":\"AccessDenied\",\"Message\":\"original service message\"}");
    };
    for (bool multipleCodes : {false, true}) {
        const auto result = TosClientImplTestPeer::request(*client, std::make_shared<TosRequest>(), multipleCodes);
        ASSERT_FALSE(result.isSuccess());
        EXPECT_EQ("AccessDenied", result.error().getCode());
        EXPECT_EQ("original service message", result.error().getMessage());
        EXPECT_EQ("request-id", result.error().getRequestId());
        EXPECT_EQ("header-ec", result.error().getEc());
        EXPECT_FALSE(result.error().isClientError());
    }
}

TEST_F(SyncErrorPropagationTest, ServiceBodyRequestIdTakesPrecedenceOverHeader) {
    transport->handler = [](const std::shared_ptr<TosRequest>&) {
        return response(403,
                        "{\"Code\":\"AccessDenied\",\"Message\":\"original service message\","
                        "\"RequestId\":\"body-request-id\",\"EC\":\"body-ec\"}");
    };
    for (bool multipleCodes : {false, true}) {
        const auto result = TosClientImplTestPeer::request(*client, std::make_shared<TosRequest>(), multipleCodes);
        ASSERT_FALSE(result.isSuccess());
        EXPECT_EQ("body-request-id", result.error().getRequestId());
        EXPECT_EQ("request-id", result.error().getRequestInfo().getRequestId());
        EXPECT_EQ("body-ec", result.error().getEc());
        EXPECT_EQ("AccessDenied", result.error().getCode());
        EXPECT_FALSE(result.error().isClientError());
    }
}

TEST_F(SyncErrorPropagationTest, MalformedErrorBodyWithoutHeaderRequestIdStillUsesRawText) {
    transport->handler = [](const std::shared_ptr<TosRequest>&) {
        auto res = response(502, "upstream failure");
        auto headers = res->getHeaders();
        headers.erase("x-tos-request-id");
        res->setHeaders(headers);
        return res;
    };
    for (bool multipleCodes : {false, true}) {
        const auto result = TosClientImplTestPeer::request(*client, std::make_shared<TosRequest>(), multipleCodes);
        ASSERT_FALSE(result.isSuccess());
        EXPECT_EQ("upstream failure", result.error().getMessage());
        EXPECT_EQ("unable to do serialization", result.error().getCode());
        EXPECT_TRUE(result.error().getRequestId().empty());
        EXPECT_TRUE(result.error().isClientError());
    }
}

TEST_F(SyncErrorPropagationTest, NonStringErrorFieldsFallBackWithoutThrowing) {
    using nlohmann::json;
    for (const std::string field : {"Code", "Message", "RequestId", "HostId", "EC"}) {
        for (const auto& value : {json(nullptr), json(123), json(false), json::array(), json::object()}) {
            const auto body = json{{field, value}}.dump();
            SCOPED_TRACE(body);
            transport->handler = [body](const std::shared_ptr<TosRequest>&) { return response(502, body); };
            for (bool multipleCodes : {false, true}) {
                Outcome<TosError, std::shared_ptr<TosResponse>> result;
                ASSERT_NO_THROW(result = TosClientImplTestPeer::request(*client, std::make_shared<TosRequest>(),
                                                                        multipleCodes));
                ASSERT_FALSE(result.isSuccess());
                EXPECT_EQ(body, result.error().getMessage());
                EXPECT_EQ("unable to do serialization", result.error().getCode());
                EXPECT_EQ(502, result.error().getStatusCode());
                EXPECT_EQ("request-id", result.error().getRequestId());
                EXPECT_EQ("header-ec", result.error().getEc());
                EXPECT_TRUE(result.error().isClientError());
            }
        }
    }
}

TEST_F(SyncErrorPropagationTest, NonObjectErrorJsonFallsBackToRawBody) {
    for (const std::string body : {"null", "[]", "123", "false", "\"error text\""}) {
        transport->handler = [body](const std::shared_ptr<TosRequest>&) { return response(502, body); };
        for (bool multipleCodes : {false, true}) {
            const auto result = TosClientImplTestPeer::request(*client, std::make_shared<TosRequest>(), multipleCodes);
            ASSERT_FALSE(result.isSuccess());
            EXPECT_EQ(body, result.error().getMessage());
            EXPECT_EQ("unable to do serialization", result.error().getCode());
            EXPECT_EQ("request-id", result.error().getRequestId());
            EXPECT_EQ(502, result.error().getStatusCode());
        }
    }
}

TEST_F(SyncErrorPropagationTest, ValidErrorFieldsSurviveMalformedOptionalFields) {
    using nlohmann::json;
    for (const std::string field : {"Code", "Message", "RequestId", "HostId", "EC"}) {
        json bodyJson = {{"Code", "AccessDenied"},
                         {"Message", "original message"},
                         {"RequestId", "body-id"},
                         {"HostId", "host-id"},
                         {"EC", "body-ec"}};
        bodyJson[field] = nullptr;
        const auto body = bodyJson.dump();
        SCOPED_TRACE(body);
        transport->handler = [body](const std::shared_ptr<TosRequest>&) { return response(403, body); };
        for (bool multipleCodes : {false, true}) {
            Outcome<TosError, std::shared_ptr<TosResponse>> result;
            ASSERT_NO_THROW(
                    result = TosClientImplTestPeer::request(*client, std::make_shared<TosRequest>(), multipleCodes));
            EXPECT_EQ(field == "Code" ? "" : "AccessDenied", result.error().getCode());
            EXPECT_EQ(field == "Message" ? "" : "original message", result.error().getMessage());
            EXPECT_EQ(field == "RequestId" ? "request-id" : "body-id", result.error().getRequestId());
            EXPECT_EQ(field == "HostId" ? "" : "host-id", result.error().getHostId());
            EXPECT_EQ(field == "EC" ? "header-ec" : "body-ec", result.error().getEc());
            EXPECT_FALSE(result.error().isClientError());
        }
    }
}

#if GTEST_HAS_DEATH_TEST && !defined(_WIN32)
TEST_F(SyncErrorPropagationTest, UploadAndCopyWorkerExceptionsDoNotTerminate) {
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
    for (const std::string transfer : {"uploadPart", "uploadPartCopy", "legacy"}) {
        for (bool unknown : {false, true}) {
            SCOPED_TRACE(transfer);
            ASSERT_EXIT(std::_Exit(workerExceptionResult(transfer, unknown)), ::testing::ExitedWithCode(0), "");
        }
    }
}

TEST_F(SyncErrorPropagationTest, DownloadUnknownWorkerExceptionDoesNotTerminate) {
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
    ASSERT_EXIT(std::_Exit(workerExceptionResult("getObject", true)), ::testing::ExitedWithCode(0), "");
}

TEST_F(SyncErrorPropagationTest, UploadAndCopyEventExceptionsDoNotTerminate) {
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
    for (bool copy : {false, true}) {
        for (bool unknown : {false, true}) {
            ASSERT_EXIT(std::_Exit(callbackExceptionResult(copy, unknown, 0)), ::testing::ExitedWithCode(0), "");
        }
    }
}

TEST_F(SyncErrorPropagationTest, CallbackExceptionKeepsOriginalFatalErrorAndCleanup) {
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
    for (bool copy : {false, true}) {
        for (bool unknown : {false, true}) {
            ASSERT_EXIT(std::_Exit(callbackExceptionResult(copy, unknown, 403)), ::testing::ExitedWithCode(0), "");
        }
    }
}

TEST_F(SyncErrorPropagationTest, CallbackExceptionKeepsOriginalRetryableErrorWithoutCleanup) {
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
    for (bool copy : {false, true}) {
        for (bool unknown : {false, true}) {
            ASSERT_EXIT(std::_Exit(callbackExceptionResult(copy, unknown, 500)), ::testing::ExitedWithCode(0), "");
        }
    }
}
#endif

TEST_F(SyncErrorPropagationTest, UploadAndCopyWorkerExceptionsKeepCheckpointAndCanResume) {
    {
        std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
        file.seekp(kPartSize);
        file.put('x');
    }
    const auto fallback = transport->handler;
    for (bool copy : {false, true}) {
        SCOPED_TRACE(copy);
        { std::ofstream checkpoint(path + ".upload"); }
        bool fail = true;
        int creates = 0;
        std::vector<std::string> parts;
        transport->handler = [&](const std::shared_ptr<TosRequest>& req) {
            const auto method = operation(req);
            if (method == "createMultipartUpload") {
                ++creates;
            }
            if (method == "headObject") {
                auto res = fallback(req);
                auto headers = res->getHeaders();
                headers["Content-Length"] = std::to_string(kPartSize + 1);
                res->setHeaders(headers);
                res->setContentLength(kPartSize + 1);
                return res;
            }
            if (method == (copy ? "uploadPartCopy" : "uploadPart")) {
                const auto number = req->getQueries().at("partNumber");
                parts.push_back(number);
                if (fail && number == "2") {
                    throw std::runtime_error("injected resumable worker failure");
                }
            }
            return fallback(req);
        };
        auto upload = uploadInput();
        upload.setEnableCheckpoint(true);
        upload.setCheckpointFile(path + ".upload");
        auto copyRequest = copyInput();
        copyRequest.setEnableCheckpoint(true);
        copyRequest.setCheckpointFile(path + ".upload");
        const auto invoke = [&]() {
            if (copy) {
                return client->resumableCopyObject(copyRequest).isSuccess();
            }
            return client->uploadFile(upload).isSuccess();
        };
        EXPECT_FALSE(invoke());
        EXPECT_TRUE(std::ifstream(path + ".upload").good());
        EXPECT_EQ(0, abortCalls.load());
        EXPECT_EQ(1, creates);
        EXPECT_EQ((std::vector<std::string>{"1", "2"}), parts);

        fail = false;
        parts.clear();
        EXPECT_TRUE(invoke());
        EXPECT_EQ(1, creates);
        EXPECT_EQ((std::vector<std::string>{"2"}), parts);
        EXPECT_FALSE(std::ifstream(path + ".upload").good());
        EXPECT_EQ(0, abortCalls.load());
    }
}

TEST_F(SyncErrorPropagationTest, WorkerExceptionWaitsForOtherWorkersBeforeReturning) {
    {
        std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
        file.seekp(kPartSize * 2);
        file.put('x');
    }
    std::mutex mutex;
    std::condition_variable cv;
    int arrived = 0;
    std::atomic<int> finished{0};
    std::atomic<int> completes{0};
    const auto fallback = transport->handler;
    transport->handler = [&](const std::shared_ptr<TosRequest>& req) {
        const auto method = operation(req);
        if (method == "completeMultipartUpload") {
            ++completes;
        }
        if (method == "uploadPart") {
            {
                std::unique_lock<std::mutex> lock(mutex);
                ++arrived;
                cv.notify_all();
                if (!cv.wait_for(lock, std::chrono::seconds(5), [&]() { return arrived == 3; })) {
                    throw std::runtime_error("test worker barrier timed out");
                }
            }
            if (req->getQueries().at("partNumber") == "1") {
                throw std::runtime_error("injected concurrent worker failure");
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            ++finished;
        }
        return fallback(req);
    };
    auto input = uploadInput();
    input.setTaskNum(3);
    const auto result = client->uploadFile(input);
    ASSERT_FALSE(result.isSuccess());
    EXPECT_TRUE(result.error().isClientError());
    EXPECT_NE(std::string::npos, result.error().getMessage().find("injected concurrent worker failure"));
    EXPECT_EQ(3, arrived);
    EXPECT_EQ(2, finished.load());
    EXPECT_EQ(0, completes.load());
    EXPECT_EQ(0, abortCalls.load());
}

TEST_F(SyncErrorPropagationTest, RejectedEndpointReturnsErrorWithoutNullResponseCrash) {
    for (const auto& endpoint : {"http://127.0.0.1", "https://tos-s3-cn-beijing.volces.com"}) {
        ClientConfig config;
        config.maxRetryCount = 0;
        TosClientImpl rejected(endpoint, "cn-beijing", StaticCredentials("ak", "sk"), config);
        auto upload = rejected.uploadFile(uploadInput());
        ASSERT_FALSE(upload.isSuccess());
        EXPECT_TRUE(upload.error().isClientError());
        EXPECT_NE(std::string::npos, upload.error().getMessage().find("please do not use"));
        auto get = rejected.getObject(GetObjectV2Input("test-bucket", "key"), nullptr, nullptr);
        ASSERT_FALSE(get.isSuccess());
        EXPECT_TRUE(get.error().isClientError());
    }
}

TEST_F(SyncErrorPropagationTest, HeadFailureIsPreservedByDownloadAndCopy) {
    failingMethod = "headObject";
    auto expected = expectedError(failingMethod, "get");
    auto download = client->downloadFile(downloadInput());
    ASSERT_FALSE(download.isSuccess());
    expectSameError(expected, download.error());
    auto copy = copyInput();
    copy.setSrcBucket("test-bucket");
    copy.setSrcKey("key");
    auto copied = client->resumableCopyObject(copy);
    ASSERT_FALSE(copied.isSuccess());
    expectSameError(expected, copied.error());
}

TEST_F(SyncErrorPropagationTest, UploadCompleteFailureRetainsNoSuchUploadContextAndCleanupOption) {
    failingMethod = "completeMultipartUpload";
    failureStatus = 404;
    failureCode = "NoSuchUpload";
    const auto expected = expectedError(failingMethod, "complete");
    for (bool cleanup : {false, true}) {
        { std::ofstream checkpoint(path + ".upload"); }
        auto input = uploadInput();
        input.setEnableCheckpoint(true);
        input.setCheckpointFile(path + ".upload");
        input.setEnableCheckpointCleanupOnNoSuchUpload(cleanup);
        const auto result = client->uploadFile(input);
        ASSERT_FALSE(result.isSuccess());
        expectSameError(expected, result.error(), false);
        EXPECT_NE(std::string::npos, result.error().getMessage().find("completed remotely, aborted, or expired"));
        EXPECT_NE(std::string::npos, result.error().getMessage().find(expected.getMessage()));
        EXPECT_EQ(!cleanup, std::ifstream(path + ".upload").good());
        std::remove((path + ".upload").c_str());
    }
}

TEST_F(SyncErrorPropagationTest, UploadCompleteNetworkErrorIsUnchanged) {
    failingMethod = "completeMultipartUpload";
    failureCurlCode = 28;
    failureStatus = -2;
    const auto expected = expectedError(failingMethod, "complete");
    const auto result = client->uploadFile(uploadInput());
    ASSERT_FALSE(result.isSuccess());
    expectSameError(expected, result.error());
}

TEST_F(SyncErrorPropagationTest, PauseDuringPartAndExplicitAbortKeepTheirMeaning) {
    auto cancel = std::make_shared<MyCancelHook>();
    cancelOnPart = cancel;
    auto input = uploadInput();
    input.setCancelHook(cancel);
    auto result = client->uploadFile(input);
    ASSERT_FALSE(result.isSuccess());
    EXPECT_EQ("the task is canceled", result.error().getMessage());
    EXPECT_EQ(0, abortCalls.load());
    cancelOnPart.reset();
    cancel = std::make_shared<MyCancelHook>();
    cancel->Cancel(true);
    input.setCancelHook(cancel);
    result = client->uploadFile(input);
    ASSERT_FALSE(result.isSuccess());
    EXPECT_EQ("the task is canceled", result.error().getMessage());
    EXPECT_EQ(1, abortCalls.load());
}

TEST_F(SyncErrorPropagationTest, DownloadLocalFailureReportsIoCauseInsteadOfCancellation) {
    const auto fallback = transport->handler;
    transport->handler = [this, fallback](const std::shared_ptr<TosRequest>& req) {
        if (operation(req) == "getObject") {
            std::remove((path + ".download.temp").c_str());
        }
        return fallback(req);
    };
    const auto result = client->downloadFile(downloadInput());
    ASSERT_FALSE(result.isSuccess());
    EXPECT_TRUE(result.error().isClientError());
    EXPECT_NE(std::string::npos, result.error().getMessage().find("failed to open download temporary file"));
}

TEST_F(SyncErrorPropagationTest, DownloadWorkerExceptionRetainsItsCause) {
    const auto fallback = transport->handler;
    transport->handler = [fallback](const std::shared_ptr<TosRequest>& req) {
        if (operation(req) == "getObject") {
            throw std::runtime_error("simulated download failure");
        }
        return fallback(req);
    };
    const auto result = client->downloadFile(downloadInput());
    ASSERT_FALSE(result.isSuccess());
    EXPECT_TRUE(result.error().isClientError());
    EXPECT_NE(std::string::npos, result.error().getMessage().find("simulated download failure"));
}

TEST_F(SyncErrorPropagationTest, FirstFailureIsNotReplacedByLaterFatalPartFailure) {
    {
        std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
        file.seekp(kPartSize);
        file.put('x');
    }
    failingMethod = "uploadPart";
    failureCurlCode = 28;
    failureStatus = -2;
    const auto expected = expectedError(failingMethod, "part");
    const auto fallback = transport->handler;
    transport->handler = [fallback](const std::shared_ptr<TosRequest>& req) {
        if (operation(req) == "uploadPart" && req->getQueries().at("partNumber") == "2") {
            return serverError(403, "LaterFailure");
        }
        return fallback(req);
    };
    const auto result = client->uploadFile(uploadInput());
    ASSERT_FALSE(result.isSuccess());
    EXPECT_EQ(1, abortCalls.load());
    expectSameError(expected, result.error());
}

TEST_F(SyncErrorPropagationTest, UploadCheckpointCanResumeAfterPartFailure) {
    {
        std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
        file.seekp(kPartSize);
        file.put('x');
    }
    { std::ofstream checkpoint(path + ".upload"); }
    auto input = uploadInput();
    input.setEnableCheckpoint(true);
    input.setCheckpointFile(path + ".upload");
    bool failPartTwo = true;
    std::vector<std::string> requestedParts;
    const auto fallback = transport->handler;
    transport->handler = [&](const std::shared_ptr<TosRequest>& req) {
        if (operation(req) == "uploadPart") {
            const auto number = req->getQueries().at("partNumber");
            requestedParts.push_back(number);
            if (number == "2" && failPartTwo) {
                return response(-2, "", 28);
            }
        }
        return fallback(req);
    };
    auto first = client->uploadFile(input);
    ASSERT_FALSE(first.isSuccess());
    EXPECT_EQ(28, first.error().getCurlErrCode());
    ASSERT_TRUE(std::ifstream(path + ".upload").good());
    EXPECT_EQ((std::vector<std::string>{"1", "2"}), requestedParts);
    failPartTwo = false;
    requestedParts.clear();
    const auto resumed = client->uploadFile(input);
    ASSERT_TRUE(resumed.isSuccess()) << resumed.error().String();
    EXPECT_EQ((std::vector<std::string>{"2"}), requestedParts);
    EXPECT_FALSE(std::ifstream(path + ".upload").good());
}

TEST_F(SyncErrorPropagationTest, DownloadAndCopyKeepUserCancellationSemantics) {
    for (bool abort : {false, true}) {
        auto cancel = std::make_shared<MyCancelHook>();
        cancel->Cancel(abort);
        auto download = downloadInput();
        download.setCancelHook(cancel);
        auto downloaded = client->downloadFile(download);
        ASSERT_FALSE(downloaded.isSuccess());
        EXPECT_EQ("the task is canceled", downloaded.error().getMessage());
        EXPECT_TRUE(downloaded.error().isClientError());
        auto copy = copyInput();
        copy.setCancelHook(cancel);
        auto copied = client->resumableCopyObject(copy);
        ASSERT_FALSE(copied.isSuccess());
        EXPECT_EQ("the task is canceled", copied.error().getMessage());
        EXPECT_TRUE(copied.error().isClientError());
    }
    EXPECT_EQ(1, abortCalls.load());
}

TEST_F(SyncErrorPropagationTest, ConcurrentFailuresKeepOneCompleteErrorAcrossUploadDownloadAndCopy) {
    {
        std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
        file.seekp(2 * kPartSize);
        file.put('x');
    }
    const auto fallback = transport->handler;
    for (const auto& stage : {"uploadPart", "getObject", "uploadPartCopy"}) {
        SCOPED_TRACE(stage);
        std::mutex mutex;
        std::condition_variable ready;
        int arrived = 0;
        transport->handler = [&, stage](const std::shared_ptr<TosRequest>& req) {
            if (operation(req) == "headObject") {
                auto res = response(200);
                res->setContentLength(2 * kPartSize + 1);
                auto headers = res->getHeaders();
                headers["Content-Length"] = std::to_string(2 * kPartSize + 1);
                res->setHeaders(headers);
                return res;
            }
            if (operation(req) != stage) {
                return fallback(req);
            }
            int id;
            {
                std::unique_lock<std::mutex> lock(mutex);
                id = ++arrived;
                ready.notify_all();
                ready.wait_for(lock, std::chrono::seconds(5), [&] { return arrived == 3; });
            }
            const auto tag = std::to_string(id);
            return response(409, "{\"Code\":\"Part" + tag + "\",\"Message\":\"failure-" + tag +
                                         "\",\"RequestId\":\"request-" + tag + "\",\"HostId\":\"host-" + tag + "\"}");
        };
        TosError error;
        if (std::string(stage) == "uploadPart") {
            auto input = uploadInput();
            input.setTaskNum(3);
            auto result = client->uploadFile(input);
            ASSERT_FALSE(result.isSuccess());
            error = result.error();
        } else if (std::string(stage) == "getObject") {
            auto input = downloadInput();
            input.setTaskNum(3);
            auto result = client->downloadFile(input);
            ASSERT_FALSE(result.isSuccess());
            error = result.error();
        } else {
            auto input = copyInput();
            input.setTaskNum(3);
            auto result = client->resumableCopyObject(input);
            ASSERT_FALSE(result.isSuccess());
            error = result.error();
        }
        EXPECT_EQ(3, arrived);
        EXPECT_EQ(409, error.getStatusCode());
        ASSERT_EQ(0u, error.getCode().find("Part"));
        const auto tag = error.getCode().substr(4);
        EXPECT_EQ("failure-" + tag, error.getMessage());
        EXPECT_EQ("request-" + tag, error.getRequestId());
        EXPECT_EQ("host-" + tag, error.getHostId());
        EXPECT_FALSE(error.isClientError());
        EXPECT_EQ(409, error.getRequestInfo().getStatusCode());
        EXPECT_FALSE(error.getRequestUrl().empty());
    }
}

TEST_F(SyncErrorPropagationTest, CopyObjectForwardsReplacementMetadata) {
    int calls = 0;
    transport->handler = [&](const std::shared_ptr<TosRequest>& request) {
        ++calls;
        const auto header = [&](const std::string& name) {
            return MapUtils::findValueByKeyIgnoreCase(request->getHeaders(), name);
        };
        EXPECT_EQ("REPLACE", header(HEADER_METADATA_DIRECTIVE));
        EXPECT_EQ("application/x-sdk-copy-test", header(http::HEADER_CONTENT_TYPE));
        EXPECT_EQ("no-cache", header(http::HEADER_CACHE_CONTROL));
        EXPECT_EQ("gzip", header(http::HEADER_CONTENT_ENCODING));
        EXPECT_EQ("zh-CN", header(http::HEADER_CONTENT_LANGUAGE));
        EXPECT_EQ(CryptoUtils::UrlEncodeChinese("attachment; filename=report.txt"),
                  header(http::HEADER_CONTENT_DISPOSITION));
        EXPECT_EQ(TimeUtils::transTimeToGmtTime(2000000000), header(http::HEADER_EXPIRES));
        return response(200, "{\"ETag\":\"copied-etag\",\"LastModified\":\"2026-01-01T00:00:00.000Z\"}");
    };
    CopyObjectV2Input input("test-bucket", "target.txt", "source-bucket", "source");
    input.setMetadataDirective(MetadataDirectiveType::REPLACE);
    input.setContentType("application/x-sdk-copy-test");
    input.setCacheControl("no-cache");
    input.setContentEncoding("gzip");
    input.setContentLanguage("zh-CN");
    input.setContentDisposition("attachment; filename=report.txt");
    input.setExpires(2000000000);
    EXPECT_TRUE(client->copyObject(input).isSuccess());
    EXPECT_EQ(1, calls);
}

TEST_F(SyncErrorPropagationTest, CopyObjectDoesNotSynthesizeReplacementMetadata) {
    int calls = 0;
    transport->handler = [&](const std::shared_ptr<TosRequest>& request) {
        ++calls;
        EXPECT_EQ("COPY", MapUtils::findValueByKeyIgnoreCase(request->getHeaders(), HEADER_METADATA_DIRECTIVE));
        for (const auto* name :
             {http::HEADER_CONTENT_TYPE, http::HEADER_CACHE_CONTROL, http::HEADER_CONTENT_ENCODING,
              http::HEADER_CONTENT_LANGUAGE, http::HEADER_CONTENT_DISPOSITION, http::HEADER_EXPIRES}) {
            EXPECT_TRUE(MapUtils::findValueByKeyIgnoreCase(request->getHeaders(), name).empty()) << name;
        }
        return response(200, "{\"ETag\":\"copied-etag\",\"LastModified\":\"2026-01-01T00:00:00.000Z\"}");
    };
    CopyObjectV2Input input("test-bucket", "target.txt", "source-bucket", "source");
    input.setMetadataDirective(MetadataDirectiveType::COPY);
    EXPECT_TRUE(client->copyObject(input).isSuccess());
    EXPECT_EQ(1, calls);
}

TEST_F(SyncErrorPropagationTest, CompleteMultipartRetryReplaysConsumedBody) {
    client->setMaxRetryCount(1);
    const CompleteMultipartUploadV2Input input("test-bucket", "key", "upload-id",
                                               {UploadedPartV2(1, "etag-one"), UploadedPartV2(2, "etag-two")});
    const auto expected = input.toJsonString();
    for (const bool readPastEnd : {false, true}) {
        SCOPED_TRACE(readPastEnd);
        std::vector<std::string> bodies;
        transport->handler = [&](const std::shared_ptr<TosRequest>& request) {
            EXPECT_EQ(http::MethodPost, request->getMethod());
            EXPECT_EQ("upload-id", request->getQueries().at("uploadId"));
            EXPECT_EQ(static_cast<int64_t>(expected.size()), request->getContentLength());
            auto body = request->getContent();
            if (!body) {
                ADD_FAILURE() << "missing completion body";
                return serverError();
            }
            std::string bytes(expected.size(), '\0');
            body->read(&bytes[0], bytes.size());
            bytes.resize(static_cast<size_t>(body->gcount()));
            bodies.push_back(bytes);
            if (bodies.size() == 1) {
                // Also exercise a consumed stream that has its EOF and fail bits set.
                if (readPastEnd) {
                    body->get();
                    EXPECT_TRUE(body->eof());
                    EXPECT_TRUE(body->fail());
                }
                return serverError(500, "InternalError");
            }
            EXPECT_EQ("attempt=1; max=1", request->getHeaders().at(http::HEADER_SDK_RETRY_COUNT));
            return response(200, "{\"ETag\":\"merged-etag\"}");
        };
        const auto result = client->completeMultipartUpload(input);
        ASSERT_TRUE(result.isSuccess());
        EXPECT_EQ("merged-etag", result.result().getETag());
        EXPECT_EQ((std::vector<std::string>{expected, expected}), bodies);
    }
}

TEST_F(SyncErrorPropagationTest, CompleteAllRetryDoesNotCreateBody) {
    client->setMaxRetryCount(1);
    int attempts = 0;
    transport->handler = [&](const std::shared_ptr<TosRequest>& request) {
        EXPECT_EQ(nullptr, request->getContent());
        EXPECT_EQ(0, request->getContentLength());
        return ++attempts == 1 ? serverError(500, "InternalError") : response(200);
    };
    CompleteMultipartUploadV2Input input("test-bucket", "key", "upload-id", {});
    input.setCompleteAll(true);
    EXPECT_TRUE(client->completeMultipartUpload(input).isSuccess());
    EXPECT_EQ(2, attempts);
}

TEST_F(SyncErrorPropagationTest, InvalidCompletionETagReturnsLocalErrorWithoutSendingChangedBytes) {
    int calls = 0;
    transport->handler = [&](const std::shared_ptr<TosRequest>&) {
        ++calls;
        return response(200);
    };
    CompleteMultipartUploadV2Input input("test-bucket", "key", "upload-id", {UploadedPartV2(1, "etag-\xc1")});
    ASSERT_NO_THROW({
        const auto result = client->completeMultipartUpload(input);
        EXPECT_FALSE(result.isSuccess());
        EXPECT_TRUE(result.error().isClientError());
        EXPECT_NE(std::string::npos, result.error().getMessage().find("failed to serialize multipart completion"));
    });
    EXPECT_EQ(0, calls);
}

TEST_F(SyncErrorPropagationTest, InvalidUploadETagPreservesCheckpointAndReturnsErrorOnResume) {
    const std::string etag = "etag-\xc1";
    const auto fallback = transport->handler;
    int creates = 0;
    transport->handler = [&](const std::shared_ptr<TosRequest>& request) {
        if (operation(request) == "createMultipartUpload") {
            ++creates;
        }
        auto result = fallback(request);
        if (operation(request) == "uploadPart") {
            auto headers = result->getHeaders();
            headers["ETag"] = etag;
            result->setHeaders(headers);
        }
        return result;
    };
    auto input = uploadInput();
    input.setEnableCheckpoint(true);
    input.setCheckpointFile(path + ".upload");
    for (int attempt = 0; attempt < 2; ++attempt) {
        ASSERT_NO_THROW({
            const auto result = client->uploadFile(input);
            EXPECT_FALSE(result.isSuccess());
            EXPECT_TRUE(result.error().isClientError());
            EXPECT_NE(std::string::npos, result.error().getMessage().find("failed to serialize multipart completion"));
        });
        ASSERT_TRUE(std::ifstream(path + ".upload").good());
        UploadFileCheckpointV2 checkpoint;
        checkpoint.load(path + ".upload");
        EXPECT_EQ("upload-id", checkpoint.getUploadId());
        ASSERT_EQ(1u, checkpoint.getPartsInfo().size());
        EXPECT_EQ(etag, checkpoint.getPartsInfo()[0].getETag());
        EXPECT_TRUE(checkpoint.getPartsInfo()[0].isCompleted());
    }
    EXPECT_EQ(1, creates);
    EXPECT_EQ(1, partCalls.load());
    EXPECT_EQ(0, abortCalls.load());
}

#ifndef _WIN32
class ScopedNoProxy {
public:
    ScopedNoProxy() {
        for (const auto& name : {"NO_PROXY", "no_proxy"}) {
            const char* previous = std::getenv(name);
            if (previous != nullptr) {
                previous_[name] = previous;
            }
            setenv(name, "*", 1);
        }
    }
    ~ScopedNoProxy() {
        for (const auto& name : {"NO_PROXY", "no_proxy"}) {
            const auto previous = previous_.find(name);
            if (previous == previous_.end()) {
                unsetenv(name);
            } else {
                setenv(name, previous->second.c_str(), 1);
            }
        }
    }

private:
    std::map<std::string, std::string> previous_;
};

TEST_F(SyncErrorPropagationTest, RealDnsFailureReachesUploadFileCaller) {
    ScopedNoProxy noProxy;
    ClientConfig config;
    config.maxRetryCount = 0;
    config.connectionTimeout = 1000;
    config.requestTimeout = 3000;
    config.isCustomDomain = true;
    TosClientImpl realClient("http://tos-sdk-error-test.invalid", "cn-beijing", StaticCredentials("ak", "sk"), config);
    const auto result = realClient.uploadFile(uploadInput());
    ASSERT_FALSE(result.isSuccess());
    EXPECT_EQ(6, result.error().getCurlErrCode()) << result.error().getMessage();
    EXPECT_EQ(-2, result.error().getStatusCode());
    EXPECT_EQ("UnexpectedStatusCode error", result.error().getCode());
    EXPECT_TRUE(result.error().isClientError());
    EXPECT_FALSE(result.error().getRequestUrl().empty());
}

TEST_F(SyncErrorPropagationTest, RealConnectionFailureReachesUploadFileCaller) {
    ScopedNoProxy noProxy;
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_GE(fd, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ASSERT_EQ(0, bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)));
    socklen_t size = sizeof(address);
    ASSERT_EQ(0, getsockname(fd, reinterpret_cast<sockaddr*>(&address), &size));
    ClientConfig config;
    config.maxRetryCount = 0;
    config.connectionTimeout = 1000;
    config.requestTimeout = 3000;
    config.isCustomDomain = true;
    TosClientImpl realClient("http://localhost:" + std::to_string(ntohs(address.sin_port)), "cn-beijing",
                             StaticCredentials("ak", "sk"), config);
    // Production endpoint validation rejects explicit ports. Only bypass that
    // guard here so the real HTTP transport can use a private ephemeral port.
    TosClientImplTestPeer::allowLocalTestPort(realClient);
    const auto result = realClient.uploadFile(uploadInput());
    close(fd);
    ASSERT_FALSE(result.isSuccess());
    EXPECT_EQ(7, result.error().getCurlErrCode()) << result.error().getMessage();
    EXPECT_EQ(-1, result.error().getStatusCode());
    EXPECT_TRUE(result.error().isClientError());
}

class LoopbackDeadKeepAliveServer {
public:
    explicit LoopbackDeadKeepAliveServer(bool expectSecondUpload) : expectSecondUpload_(expectSecondUpload) {
        listenFd_ = socket(AF_INET, SOCK_STREAM, 0);
        EXPECT_GE(listenFd_, 0);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        EXPECT_EQ(0, bind(listenFd_, reinterpret_cast<sockaddr*>(&address), sizeof(address)));
        EXPECT_EQ(0, listen(listenFd_, 4));
        socklen_t len = sizeof(address);
        EXPECT_EQ(0, getsockname(listenFd_, reinterpret_cast<sockaddr*>(&address), &len));
        port_ = ntohs(address.sin_port);

        thread_ = std::thread([this] {
            const int first = accept(listenFd_, nullptr, nullptr);
            if (first < 0)
                return;
            ++acceptedConnections_;
            std::string warmup;
            char buffer[4096];
            while (warmup.find("\r\n\r\n") == std::string::npos) {
                const ssize_t got = recv(first, buffer, sizeof(buffer), 0);
                if (got <= 0)
                    break;
                warmup.append(buffer, static_cast<size_t>(got));
            }
            const std::string warmResp =
                    "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nx-tos-request-id: warm-1\r\nConnection: keep-alive\r\n\r\n";
            (void)send(first, warmResp.data(), warmResp.size(), 0);

            // Read the reused upload request on Connection 1, then close with FIN and 0 response bytes.
            std::string dropped;
            size_t headerEnd = std::string::npos;
            size_t contentLen = 0;
            while (true) {
                const ssize_t got = recv(first, buffer, sizeof(buffer), 0);
                if (got <= 0)
                    break;
                dropped.append(buffer, static_cast<size_t>(got));
                if (headerEnd == std::string::npos) {
                    headerEnd = dropped.find("\r\n\r\n");
                    if (headerEnd != std::string::npos) {
                        contentLen = parseContentLength(dropped.substr(0, headerEnd));
                    }
                }
                if (headerEnd != std::string::npos && dropped.size() >= headerEnd + 4 + contentLen)
                    break;
            }
            shutdown(first, SHUT_WR);
            close(first);

            if (!expectSecondUpload_)
                return;

            const int second = accept(listenFd_, nullptr, nullptr);
            if (second < 0)
                return;
            ++acceptedConnections_;
            std::string raw;
            size_t secondHeaderEnd = std::string::npos;
            size_t secondLen = 0;
            while (true) {
                const ssize_t got = recv(second, buffer, sizeof(buffer), 0);
                if (got <= 0)
                    break;
                raw.append(buffer, static_cast<size_t>(got));
                if (secondHeaderEnd == std::string::npos) {
                    secondHeaderEnd = raw.find("\r\n\r\n");
                    if (secondHeaderEnd != std::string::npos) {
                        secondLen = parseContentLength(raw.substr(0, secondHeaderEnd));
                    }
                }
                if (secondHeaderEnd != std::string::npos && raw.size() >= secondHeaderEnd + 4 + secondLen)
                    break;
            }
            std::string body;
            if (secondHeaderEnd != std::string::npos) {
                body = raw.substr(secondHeaderEnd + 4, secondLen);
                std::lock_guard<std::mutex> lock(mutex_);
                replayedBody_ = body;
            }
            const uint64_t crc = CRC64::CalcCRC(0, const_cast<char*>(body.data()), body.size());
            const std::string okResp = "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nETag: \"rewound-etag\"\r\n"
                                       "x-tos-request-id: req-rewound\r\nx-tos-hash-crc64ecma: " +
                                       std::to_string(crc) + "\r\nConnection: close\r\n\r\n";
            (void)send(second, okResp.data(), okResp.size(), 0);
            close(second);
        });
    }

    ~LoopbackDeadKeepAliveServer() {
        stop();
    }

    void stop() {
        if (listenFd_ >= 0) {
            shutdown(listenFd_, SHUT_RDWR);
            close(listenFd_);
            listenFd_ = -1;
        }
        if (thread_.joinable()) {
            thread_.join();
        }
    }

    std::string endpoint() const {
        return "http://localhost:" + std::to_string(port_);
    }

    int acceptedConnections() const {
        return acceptedConnections_.load();
    }

    std::string replayedBody() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return replayedBody_;
    }

private:
    static size_t parseContentLength(const std::string& headers) {
        for (const char* key : {"Content-Length:", "content-length:"}) {
            const auto pos = headers.find(key);
            if (pos != std::string::npos) {
                return static_cast<size_t>(std::strtoull(headers.c_str() + pos + 15, nullptr, 10));
            }
        }
        return 0;
    }

    bool expectSecondUpload_ = true;
    int listenFd_ = -1;
    uint16_t port_ = 0;
    std::atomic<int> acceptedConnections_{0};
    mutable std::mutex mutex_;
    std::string replayedBody_;
    std::thread thread_;
};

TEST_F(SyncErrorPropagationTest, DeadKeepAliveRewindsSeekablePutAndUploadPartWithExactCrc64) {
    ScopedNoProxy noProxy;
    InitializeClient();

    const std::string prefix = "unwanted-prefix:";
    std::string payload(64 * 1024, '\0');
    for (size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<char>('A' + (i % 26));
    }

    // 1. PutObjectV2 from non-zero stream offset with CRC64 enabled.
    {
        LoopbackDeadKeepAliveServer server(true);
        ClientConfig config;
        config.maxConnections = 1;
        config.maxRetryCount = 0;
        config.enableCRC = true;
        config.isCustomDomain = true;
        TosClientImpl realClient(server.endpoint(), "cn-beijing", StaticCredentials("ak", "sk"), config);
        TosClientImplTestPeer::allowLocalTestPort(realClient);

        ASSERT_TRUE(realClient.headBucket(HeadBucketV2Input("b")).isSuccess());
        auto stream = std::make_shared<std::stringstream>(prefix + payload);
        stream->seekg(static_cast<std::streamoff>(prefix.size()), std::ios::beg);
        PutObjectV2Input putIn("b", "k", stream);
        putIn.setContentLength(static_cast<int64_t>(payload.size()));
        const auto out = realClient.putObject(putIn);
        server.stop();
        ASSERT_TRUE(out.isSuccess()) << out.error().getMessage();
        EXPECT_EQ(2, server.acceptedConnections());
        EXPECT_EQ(payload, server.replayedBody());
    }

    // 2. UploadPartV2 from non-zero stream offset with CRC64 enabled.
    {
        LoopbackDeadKeepAliveServer server(true);
        ClientConfig config;
        config.maxConnections = 1;
        config.maxRetryCount = 0;
        config.enableCRC = true;
        config.isCustomDomain = true;
        TosClientImpl realClient(server.endpoint(), "cn-beijing", StaticCredentials("ak", "sk"), config);
        TosClientImplTestPeer::allowLocalTestPort(realClient);

        ASSERT_TRUE(realClient.headBucket(HeadBucketV2Input("b")).isSuccess());
        auto stream = std::make_shared<std::stringstream>(prefix + payload);
        stream->seekg(static_cast<std::streamoff>(prefix.size()), std::ios::beg);
        UploadPartV2Input partIn("b", "k", "uid-1", static_cast<int64_t>(payload.size()), 1, stream);
        auto outCrc = std::make_shared<uint64_t>(0);
        const auto out = realClient.uploadPart(partIn, outCrc);
        server.stop();
        ASSERT_TRUE(out.isSuccess()) << out.error().getMessage();
        EXPECT_EQ(2, server.acceptedConnections());
        EXPECT_EQ(payload, server.replayedBody());
    }
}

TEST_F(SyncErrorPropagationTest, DeadKeepAliveDisablesSilentReplayForNonIdempotentAppend) {
    ScopedNoProxy noProxy;
    InitializeClient();
    LoopbackDeadKeepAliveServer server(false);

    ClientConfig config;
    config.maxConnections = 1;
    config.maxRetryCount = 2;
    config.enableCRC = true;
    config.isCustomDomain = true;
    TosClientImpl realClient(server.endpoint(), "cn-beijing", StaticCredentials("ak", "sk"), config);
    TosClientImplTestPeer::allowLocalTestPort(realClient);

    ASSERT_TRUE(realClient.headBucket(HeadBucketV2Input("b")).isSuccess());
    // Set bucket type via custom-domain FNS fallback: test V1 appendObject directly (no headBucket probe).
    auto appendStream = std::make_shared<std::stringstream>("append-delta-bytes");
    const auto out = realClient.appendObject("b", "k", appendStream, 0);
    server.stop();
    ASSERT_FALSE(out.isSuccess());
    EXPECT_TRUE(out.error().getCurlErrCode() == CURLE_SEND_FAIL_REWIND ||
                out.error().getCurlErrCode() == CURLE_READ_ERROR)
            << "unexpected curl error code: " << out.error().getCurlErrCode();
    EXPECT_EQ(1, server.acceptedConnections());
    EXPECT_TRUE(server.replayedBody().empty());
}

TEST_F(SyncErrorPropagationTest, OuterRetryRewindsEofStreamsAndRejectsBadStreams) {
    const std::string prefix = "header:";
    const std::string payload = "exact-payload-after-eof-and-503";
    const uint64_t expectedCrc = CRC64::CalcCRC(0, const_cast<char*>(payload.data()), payload.size());

    ClientConfig retryCfg;
    retryCfg.maxRetryCount = 2;
    retryCfg.enableCRC = true;
    TosClientImpl retryClient("https://unit-test.invalid", "cn-beijing", StaticCredentials("ak", "sk"), retryCfg);
    TosClientImplTestPeer::setTransport(retryClient, transport);

    int attempts = 0;
    std::vector<std::string> observedBodies;
    transport->handler = [&](const std::shared_ptr<TosRequest>& req) {
        ++attempts;
        auto content = req->getContent();
        std::string buf(payload.size() + 32, '\0');
        // Intentionally read past EOF so both eofbit and failbit are set.
        content->read(&buf[0], static_cast<std::streamsize>(buf.size()));
        observedBodies.push_back(buf.substr(0, static_cast<size_t>(content->gcount())));
        if (attempts == 1) {
            return response(http::otherErr, "", CURLE_RECV_ERROR);
        }
        if (attempts == 2) {
            return serverError(503, "ServiceUnavailable");
        }
        auto ok = response(200, "");
        ok->setHeaders({{"x-tos-request-id", "req-ok"},
                        {"ETag", "\"etag-ok\""},
                        {"x-tos-hash-crc64ecma", std::to_string(expectedCrc)}});
        ok->setHashCrc64Result(expectedCrc);
        return ok;
    };

    auto putStream = std::make_shared<std::stringstream>(prefix + payload);
    putStream->seekg(static_cast<std::streamoff>(prefix.size()), std::ios::beg);
    PutObjectV2Input putIn("bucket-name", "object-key", putStream);
    putIn.setContentLength(static_cast<int64_t>(payload.size()));
    const auto putOut = retryClient.putObject(putIn);
    ASSERT_TRUE(putOut.isSuccess()) << putOut.error().getMessage();
    EXPECT_EQ(3, attempts);
    ASSERT_EQ(3u, observedBodies.size());
    EXPECT_EQ(payload, observedBodies[0]);
    EXPECT_EQ(payload, observedBodies[1]);
    EXPECT_EQ(payload, observedBodies[2]);

    // Corrupted stream (badbit) must never retry.
    attempts = 0;
    observedBodies.clear();
    transport->handler = [&](const std::shared_ptr<TosRequest>& req) {
        ++attempts;
        req->getContent()->setstate(std::ios::badbit);
        return response(http::otherErr, "", CURLE_RECV_ERROR);
    };
    auto badStream = std::make_shared<std::stringstream>(payload);
    PutObjectV2Input badIn("bucket-name", "object-key", badStream);
    EXPECT_FALSE(retryClient.putObject(badIn).isSuccess());
    EXPECT_EQ(1, attempts);

    // Structured retry & outer-rewind-failure logs must be emitted at WARN level without leaking queries.
    std::ostringstream logStream;
    auto sink = std::make_shared<spdlog::sinks::ostream_sink_mt>(logStream);
    auto testLogger = std::make_shared<spdlog::logger>("sync-retry-diag", sink);
    testLogger->set_level(spdlog::level::warn);
    auto prevLogger = LogUtils::SetLogger(testLogger);
    struct RestoreLogger {
        std::shared_ptr<spdlog::logger> prev;
        ~RestoreLogger() {
            LogUtils::SetLogger(std::move(prev));
        }
    } restore{prevLogger};

    attempts = 0;
    transport->handler = [&](const std::shared_ptr<TosRequest>& req) {
        ++attempts;
        if (attempts == 1) {
            auto r = serverError(503, "ServiceUnavailable");
            r->setHeaders({{"x-tos-request-id", "req-retry-503"}});
            return r;
        }
        req->getContent()->setstate(std::ios::badbit);
        return response(http::otherErr, "", CURLE_RECV_ERROR);
    };
    auto diagStream = std::make_shared<std::stringstream>(payload);
    PutObjectV2Input diagIn("bucket-name", "diag key", diagStream);
    EXPECT_FALSE(retryClient.putObject(diagIn).isSuccess());
    EXPECT_EQ(2, attempts);
    testLogger->flush();
    const std::string logs = logStream.str();
    EXPECT_NE(std::string::npos, logs.find("event=tos_sdk_request_retry"));
    EXPECT_NE(std::string::npos, logs.find("operation=putObject"));
    EXPECT_NE(std::string::npos, logs.find("request_id=req-retry-503"));
    EXPECT_NE(std::string::npos, logs.find("event=tos_sdk_upload_body_rewind_failed"));
    EXPECT_NE(std::string::npos, logs.find("source=outer_retry reason=stream_bad"));
}
#endif
}  // namespace
