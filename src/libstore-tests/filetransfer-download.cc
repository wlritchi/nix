#include <array>
#include <future>
#include <thread>

#include <gtest/gtest.h>

#include "nix/store/filetransfer.hh"
#include "nix/store/tests/libstore-network.hh"
#include "nix/util/file-system.hh"
#include "nix/util/finally.hh"
#include "nix/util/os-string.hh"
#include "nix/util/processes.hh"
#include "nix/util/serialise.hh"

namespace nix {

using testing::LibStoreNetworkTest;

/**
 * Serves the files in a temporary directory over plain HTTP. The responses
 * use chunked transfer encoding with small chunks, so that curl calls the
 * write callback several times for each read from the socket.
 */
class FileTransferHttpTest : public LibStoreNetworkTest
{
    AutoDelete delTmpDir;

protected:
    std::filesystem::path tmpDir;
    Pid serverPid;
    uint16_t port = 0;

    void SetUp() override
    {
        LibStoreNetworkTest::SetUp();
        if (IsSkipped())
            return;

        tmpDir = createTempDir();
        delTmpDir = AutoDelete(tmpDir);

        const auto script = OS_STR(R"(
import os
from http.server import ThreadingHTTPServer, BaseHTTPRequestHandler

class Handler(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'

    def do_GET(self):
        with open(os.path.basename(self.path), 'rb') as f:
            data = f.read()
        self.send_response(200)
        self.send_header('Transfer-Encoding', 'chunked')
        self.end_headers()
        for i in range(0, len(data), 1024):
            chunk = data[i:i + 1024]
            self.wfile.write(b'%x\r\n%s\r\n' % (len(chunk), chunk))
        self.wfile.write(b'0\r\n\r\n')

    def log_message(self, *args):
        pass

httpd = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
print(httpd.server_address[1], flush=True)
os.close(1)
httpd.serve_forever()
)");

        Pipe portfile;
        portfile.create();

        serverPid = spawnProgram(
            {
                .program = OS_STR("python3"),
                .lookupPath = true,
                .args = {OS_STR("-u"), OS_STR("-c"), script},
                .chdir = tmpDir,
            },
            std::to_array<FdRedirection>({
                {.from = portfile.writeSide.get(), .to = FdRedirection::stdOut},
            }));

        portfile.writeSide.close();
        port = string2Int<uint16_t>(chomp(drainFD(portfile.readSide.get()))).value();
    }

    void TearDown() override
    {
        if (serverPid)
            serverPid.kill();
        delTmpDir.deletePath();
    }
};

/**
 * Regression test for a download that stalls forever when resuming a
 * paused transfer causes curl to pause it again.
 *
 * A download buffer of 1 byte makes the transfer pause after each write.
 * Since curl 8.24, resuming a paused transfer writes the data that curl
 * held back during the pause before `curl_easy_pause()` returns, which
 * then pauses the transfer again.
 */
TEST_F(FileTransferHttpTest, downloadSurvivesRepauseOnUnpause)
{
    std::string contents;
    contents.reserve(1024 * 1024);
    for (size_t i = 0; contents.size() < 1024 * 1024; ++i)
        contents += std::to_string(i) + "\n";
    writeFile(tmpDir / "data", contents);

    auto oldBufferSize = fileTransferSettings.downloadBufferSize.get();
    fileTransferSettings.downloadBufferSize = 1;
    Finally restoreBufferSize([&]() { fileTransferSettings.downloadBufferSize = oldBufferSize; });

    auto fileTransfer = makeFileTransfer();
    auto sink = std::make_shared<StringSink>();
    auto done = std::make_shared<std::promise<void>>();
    auto result = done->get_future();

    /* Download on a separate thread, so that a stalled transfer fails the
       test instead of blocking it forever. The thread owns everything that
       it uses, so that it can outlive the test. */
    std::thread([fileTransfer, sink, done, uri = fmt("http://127.0.0.1:%d/data", port)]() {
        try {
            fileTransfer->download(FileTransferRequest(VerbatimURL{uri}), *sink);
            done->set_value();
        } catch (...) {
            done->set_exception(std::current_exception());
        }
    }).detach();

    ASSERT_EQ(result.wait_for(std::chrono::seconds(60)), std::future_status::ready) << "download stalled";
    result.get();
    ASSERT_EQ(sink->s.size(), contents.size());
    EXPECT_TRUE(sink->s == contents);
}

} // namespace nix
