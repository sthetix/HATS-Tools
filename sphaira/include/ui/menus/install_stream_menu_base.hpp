#pragma once

#include "ui/menus/menu_base.hpp"
#include "yati/source/stream.hpp"

#include <atomic>
#include <cstddef>

namespace sphaira::ui::menu::stream {

enum class State {
    // not connected.
    None,
    // just connected, starts the transfer.
    Connected,
    // set whilst transfer is in progress.
    Progress,
    // set when the transfer is finished.
    Done,
    // failed to connect.
    Failed,
};

using OnInstallStart = std::function<bool(const char* path)>;
using OnInstallWrite = std::function<bool(const void* buf, size_t size)>;
using OnInstallClose = std::function<void()>;

struct Stream final : yati::source::Stream {
    Stream(const fs::FsPath& path, std::stop_token token);

    Result ReadChunk(void* buf, s64 size, u64* bytes_read) override;
    bool Push(const void* buf, s64 size);
    void Disable();

    // the installer no longer needs data from this stream, make any pending
    // (and future) Push() return immediately instead of blocking.
    void SetInstallFinished();

    auto& GetPath() const { return m_path; }

private:
    // waits on the condvar until signalled or the short timeout expires.
    // m_mutex must be held; a timeout is not an error, the caller re-checks.
    void Wait(CondVar* cv);

    fs::FsPath m_path{};
    std::stop_token m_token{};
    std::vector<u8> m_buffer{};
    size_t m_capacity{};
    size_t m_read_pos{};
    size_t m_write_pos{};
    size_t m_size{};
    CondVar m_can_read{};
    CondVar m_can_write{};
    std::atomic_bool m_install_done{};

public:
    Mutex m_mutex{};
    std::atomic_bool m_active{};
};

struct Menu : MenuBase {
    Menu(const std::string& title, u32 flags);
    virtual ~Menu();

    virtual void Update(Controller* controller, TouchInfo* touch);
    virtual void Draw(NVGcontext* vg, Theme* theme);
    virtual void OnDisableInstallMode() = 0;

protected:
    bool OnInstallStart(const char* path);
    bool OnInstallWrite(const void* buf, size_t size);
    void OnInstallClose();

private:
    std::unique_ptr<Stream> m_source{};
    Thread m_thread{};
    Mutex m_mutex{};
    State m_state{State::None};
};

} // namespace sphaira::ui::menu::stream
