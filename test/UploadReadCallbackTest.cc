#include <gtest/gtest.h>
#include <stdexcept>
#include "spdlog/sinks/ostream_sink.h"

// Exercise the actual private curl callback without exposing a public test API.
#include "transport/http/HttpClient.cc"

using namespace VolcengineTos;

namespace {
class FaultBuffer : public std::streambuf {
public:
    enum Mode { Negative, Excessive, Throw };
    explicit FaultBuffer(Mode mode) : mode_(mode) {
    }

protected:
    std::streamsize xsgetn(char*, std::streamsize n) override {
        if (mode_ == Throw) {
            throw std::runtime_error("source read failed");
        }
        return mode_ == Negative ? -1 : n + 1;
    }

private:
    Mode mode_;
};

class UploadReadCallbackTest : public ::testing::Test {
protected:
    HttpRequest request;
    ResourceManager state{};
    char buffer[16]{};

    void SetUp() override {
        state.httpReq = &request;
        state.total = 6;
        state.enableCrc64 = true;
        state.dataTransferType = 1;
        state.initCrc64Value = 0;
        state.initialBodyPos = std::streampos(-1);
        request.setBody(std::make_shared<std::stringstream>("abcdef"));
    }

    size_t read(size_t n = 16) {
        return sendBody(buffer, 1, n, &state);
    }

    void expectAbort() {
        EXPECT_EQ(static_cast<size_t>(CURL_READFUNC_ABORT), read());
        EXPECT_EQ(0, state.send);
        EXPECT_EQ(0u, state.sendCrc64Value);
    }
};

TEST_F(UploadReadCallbackTest, NormalReadsRespectLengthAndCrc) {
    state.total = 5;
    EXPECT_EQ(3u, read(3));
    EXPECT_EQ(2u, read());
    EXPECT_EQ(0u, read());
    EXPECT_EQ(5, state.send);
    EXPECT_EQ(CRC64::CalcCRC(0, const_cast<char*>("abcde"), 5), state.sendCrc64Value);
    EXPECT_EQ('f', request.Body()->peek());
}

TEST_F(UploadReadCallbackTest, UnknownLengthAcceptsPartialFinalRead) {
    state.total = -1;
    EXPECT_EQ(6u, read());
    EXPECT_EQ(0u, read());
    EXPECT_EQ(6, state.send);
}

TEST_F(UploadReadCallbackTest, PrematureEofAborts) {
    state.total = 7;
    expectAbort();
}

TEST_F(UploadReadCallbackTest, NegativeAndExcessiveCountsAbortBeforeCrc) {
    for (auto mode : {FaultBuffer::Negative, FaultBuffer::Excessive}) {
        FaultBuffer source(mode);
        request.setBody(std::make_shared<std::iostream>(&source));
        expectAbort();
    }
}

TEST_F(UploadReadCallbackTest, StreamExceptionsAndBadStateAbort) {
    FaultBuffer source(FaultBuffer::Throw);
    request.setBody(std::make_shared<std::iostream>(&source));
    expectAbort();
    request.setBody(std::make_shared<std::iostream>(&source));
    request.Body()->exceptions(std::ios::badbit);
    expectAbort();
}

TEST_F(UploadReadCallbackTest, EofExceptionDoesNotEscapeCallback) {
    request.Body()->exceptions(std::ios::failbit);
    state.total = 7;
    expectAbort();
}

TEST_F(UploadReadCallbackTest, ProgressExceptionDoesNotEscapeCallback) {
    state.progress = [](const std::shared_ptr<DataTransferStatus>&) { throw std::runtime_error("progress failed"); };
    expectAbort();
}

TEST_F(UploadReadCallbackTest, CompletionProgressExceptionDoesNotEscapeCallback) {
    state.dataTransferType = 2;
    state.progress = [](const std::shared_ptr<DataTransferStatus>&) { throw std::runtime_error("progress failed"); };
    EXPECT_EQ(static_cast<size_t>(CURL_READFUNC_ABORT), read());
    EXPECT_EQ(0u, state.sendCrc64Value);
}

TEST_F(UploadReadCallbackTest, EmptyUnknownStreamIsNormalEof) {
    request.setBody(std::make_shared<std::stringstream>());
    state.total = -1;
    EXPECT_EQ(0u, read());
    EXPECT_EQ(0, state.send);
}

TEST_F(UploadReadCallbackTest, InvalidLengthsAbortBeforeReading) {
    state.send = -1;
    EXPECT_EQ(static_cast<size_t>(CURL_READFUNC_ABORT), read());
    state.send = 7;
    EXPECT_EQ(static_cast<size_t>(CURL_READFUNC_ABORT), read());
    state.send = 0;
    EXPECT_EQ(static_cast<size_t>(CURL_READFUNC_ABORT),
              sendBody(buffer, 2, (std::numeric_limits<size_t>::max)(), &state));
    state.total = -1;
    EXPECT_EQ(static_cast<size_t>(CURL_READFUNC_ABORT), read((std::numeric_limits<size_t>::max)()));
    state.send = (std::numeric_limits<int64_t>::max)();
    EXPECT_EQ(static_cast<size_t>(CURL_READFUNC_ABORT), read());
    EXPECT_EQ(0u, state.sendCrc64Value);
}

TEST_F(UploadReadCallbackTest, NullBodyAndEmptyRequests) {
    request.setBody(nullptr);
    expectAbort();
    state.total = 0;
    EXPECT_EQ(0u, read());
    EXPECT_EQ(0u, read(0));
    EXPECT_EQ(static_cast<size_t>(CURL_READFUNC_ABORT), sendBody(buffer, 1, 1, nullptr));
}

TEST_F(UploadReadCallbackTest, SeekBodyRewindsNonZeroOffsetAndResetsCrc64) {
    auto body = std::make_shared<std::stringstream>("skip:abcdef");
    body->seekg(5, std::ios::beg);
    request.setBody(body);
    state.total = 6;
    state.initCrc64Value = 0x99887766ULL;
    state.sendCrc64Value = state.initCrc64Value;
    state.recvCrc64Value = state.initCrc64Value;
    state.initialBodyPos = body->tellg();
    state.progress = [](const std::shared_ptr<DataTransferStatus>&) {};

    EXPECT_EQ(4u, read(4));
    EXPECT_EQ(2u, read(4));
    EXPECT_EQ(3, state.dataTransferType);
    // Simulate reading past EOF setting eofbit | failbit.
    char extra = 0;
    body->read(&extra, 1);
    ASSERT_TRUE(body->eof());
    ASSERT_TRUE(body->fail());

    EXPECT_EQ(CURL_SEEKFUNC_OK, seekBody(&state, 0, SEEK_SET));
    EXPECT_EQ(0, state.send);
    EXPECT_EQ(state.initCrc64Value, state.sendCrc64Value);
    EXPECT_EQ(state.initCrc64Value, state.recvCrc64Value);
    EXPECT_EQ(2, state.dataTransferType);
    EXPECT_EQ(std::streampos(5), body->tellg());

    EXPECT_EQ(6u, read(6));
    EXPECT_EQ(0u, read(6));
    EXPECT_EQ("abcdef", std::string(buffer, 6));
    EXPECT_EQ(CRC64::CalcCRC(state.initCrc64Value, const_cast<char*>("abcdef"), 6), state.sendCrc64Value);
}

TEST_F(UploadReadCallbackTest, SeekBodyRejectsInvalidOffsetsBadStreamsAndExceptions) {
    state.initialBodyPos = std::streampos(0);
    EXPECT_EQ(CURL_SEEKFUNC_FAIL, seekBody(nullptr, 0, SEEK_SET));
    EXPECT_EQ(CURL_SEEKFUNC_CANTSEEK, seekBody(&state, 4, SEEK_SET));
    EXPECT_EQ(CURL_SEEKFUNC_CANTSEEK, seekBody(&state, 0, SEEK_END));

    request.Body()->setstate(std::ios::badbit);
    EXPECT_EQ(CURL_SEEKFUNC_FAIL, seekBody(&state, 0, SEEK_SET));

    class ThrowingSeekBuffer : public std::streambuf {
    protected:
        pos_type seekpos(pos_type, std::ios_base::openmode) override {
            throw std::runtime_error("seek failed");
        }
    };
    ThrowingSeekBuffer throwingSeek;
    request.setBody(std::make_shared<std::iostream>(&throwingSeek));
    EXPECT_EQ(CURL_SEEKFUNC_FAIL, seekBody(&state, 0, SEEK_SET));
}

TEST_F(UploadReadCallbackTest, EmitsSanitizedStructuredLogsOnRewindFailureAndTruncatedAbort) {
    std::ostringstream logStream;
    auto sink = std::make_shared<spdlog::sinks::ostream_sink_mt>(logStream);
    auto testLogger = std::make_shared<spdlog::logger>("upload-callback-diag", sink);
    testLogger->set_level(spdlog::level::warn);
    auto prevLogger = LogUtils::SetLogger(testLogger);
    struct RestoreLogger {
        std::shared_ptr<spdlog::logger> prev;
        ~RestoreLogger() {
            LogUtils::SetLogger(std::move(prev));
        }
    } restore{prevLogger};

    Url url("https://tos.example.com/bucket/key%0Aname?X-Tos-Signature=secret-token-123");
    request.setMethod("PUT");
    request.setOperation("putObject");
    request.setUrl(url);
    state.initialBodyPos = std::streampos(1);
    request.Body()->seekg(1, std::ios::beg);
    state.total = 5;

    EXPECT_EQ(3u, read(3));
    EXPECT_EQ(CURL_SEEKFUNC_OK, seekBody(&state, 0, SEEK_SET));

    request.Body()->setstate(std::ios::badbit);
    EXPECT_EQ(CURL_SEEKFUNC_FAIL, seekBody(&state, 0, SEEK_SET));

    request.setBody(std::make_shared<std::stringstream>("ab"));
    state.total = 10;
    state.send = 0;
    EXPECT_EQ(static_cast<size_t>(CURL_READFUNC_ABORT), read(10));

    testLogger->flush();
    const std::string logs = logStream.str();
    EXPECT_NE(std::string::npos, logs.find("event=tos_sdk_upload_body_rewound"));
    EXPECT_NE(std::string::npos, logs.find("operation=putObject"));
    EXPECT_NE(std::string::npos, logs.find("prior_sent_bytes=3"));
    EXPECT_NE(std::string::npos, logs.find("event=tos_sdk_upload_body_rewind_failed"));
    EXPECT_NE(std::string::npos, logs.find("reason=stream_bad_before_seek"));
    EXPECT_NE(std::string::npos, logs.find("event=tos_sdk_upload_body_read_aborted"));
    EXPECT_NE(std::string::npos, logs.find("reason=unexpected_eof_truncated"));
    EXPECT_EQ(std::string::npos, logs.find("secret-token-123"));
}
}  // namespace
