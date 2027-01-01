#include "ui/menus/firmware_menu.hpp"

#include "ui/nvg_util.hpp"
#include "ui/option_box.hpp"
#include "ui/progress_box.hpp"
#include "ui/error_box.hpp"
#include "ui/menus/filebrowser.hpp"

#include "app.hpp"
#include "log.hpp"
#include "download.hpp"
#include "fs.hpp"
#include "i18n.hpp"
#include "yyjson_helper.hpp"
#include "hats_version.hpp"
#include "threaded_file_transfer.hpp"
#include "ams_su.h"

#include <yyjson.h>
#include <cstring>
#include <sstream>
#include <memory>
#include <functional>
#include <algorithm>
#include <cctype>

namespace sphaira::ui::menu::hats {

namespace {

constexpr const char* CACHE_PATH = "/switch/hats-tools/cache/hats";
constexpr const char* RELEASES_CACHE = "/switch/hats-tools/cache/hats/firmware_releases.json";
constexpr const char* HATS_RELEASES_CACHE = "/switch/hats-tools/cache/hats/hats_releases.json";
constexpr const char* FUSES_CACHE = "/switch/hats-tools/cache/hats/fuses.json";
constexpr const char* FUSES_URL = "https://raw.githubusercontent.com/sthetix/FuseNCA/master/fuses.json";
constexpr const char* DOWNLOAD_TEMP = "/switch/hats-tools/cache/hats/firmware.zip";
constexpr const char* FIRMWARE_DEST = "/firmware";
constexpr size_t UPDATE_TASK_BUFFER_SIZE = 0x100000;

struct FirmwareValidation {
    AmsSuUpdateInformation info{};
    AmsSuUpdateValidationInfo validation{};
};

struct HatsSupportInfo {
    std::string release_name;
    std::string supported_firmware;
};

std::string FormatFirmwareVersion(u32 version) {
    return std::to_string((version >> 26) & 0x1f) + "." +
           std::to_string((version >> 20) & 0x1f) + "." +
           std::to_string((version >> 16) & 0xf);
}

std::string BuildFirmwareServicePath(const fs::FsPath& path) {
    std::string service_path = path.s;
    if (service_path.empty()) {
        service_path = FIRMWARE_DEST;
    }
    if (service_path.back() != '/') {
        service_path += '/';
    }
    return service_path;
}

Result ValidateFirmware(FirmwareValidation* out, const fs::FsPath& path) {
    Result rc = amssuInitialize();
    if (R_FAILED(rc)) return rc;
    ON_SCOPE_EXIT(amssuExit());

    const auto service_path = BuildFirmwareServicePath(path);
    R_TRY(amssuGetUpdateInformation(&out->info, service_path.c_str()));
    R_TRY(amssuValidateUpdate(&out->validation, service_path.c_str()));
    return out->validation.result;
}

Result InstallValidatedFirmware(ProgressBox* pbox, const fs::FsPath& path) {
    Result rc = amssuInitialize();
    if (R_FAILED(rc)) return rc;
    ON_SCOPE_EXIT(amssuExit());

    bool applet_home_blocked = false;
    bool hiddbg_home_blocked = false;

    if (App::IsApplication()) {
        rc = appletBeginBlockingHomeButtonShortAndLongPressed(0);
        if (R_FAILED(rc)) {
            log_write("firmware: failed to block home button: 0x%X\n", rc);
            return rc;
        }
        applet_home_blocked = true;
    } else {
        rc = hiddbgInitialize();
        if (R_FAILED(rc)) {
            log_write("firmware: hiddbg initialize failed: 0x%X\n", rc);
            return rc;
        }
        rc = hiddbgDeactivateHomeButton();
        if (R_FAILED(rc)) {
            log_write("firmware: failed to deactivate home button: 0x%X\n", rc);
            hiddbgExit();
            return rc;
        }
        hiddbg_home_blocked = true;
    }
    ON_SCOPE_EXIT(
        if (applet_home_blocked) {
            appletEndBlockingHomeButtonShortAndLongPressed();
        }
        if (hiddbg_home_blocked) {
            hiddbgExit();
        }
    );

    const auto service_path = BuildFirmwareServicePath(path);
    pbox->NewTransfer("Setting up system update...");
    R_TRY(amssuSetupUpdate(nullptr, UPDATE_TASK_BUFFER_SIZE, service_path.c_str(), true));

    AsyncResult prepare{};
    R_TRY(amssuRequestPrepareUpdate(&prepare));
    ON_SCOPE_EXIT(asyncResultClose(&prepare));
    pbox->NewTransfer("Preparing system update...");

    while (true) {
        rc = asyncResultWait(&prepare, 0);
        if (R_FAILED(rc) && rc != 0xea01) return rc;
        if (R_SUCCEEDED(rc)) R_TRY(asyncResultGet(&prepare));

        bool prepared = false;
        R_TRY(amssuHasPreparedUpdate(&prepared));
        if (prepared) break;

        NsSystemUpdateProgress progress{};
        R_TRY(amssuGetPrepareUpdateProgress(&progress));
        pbox->UpdateTransfer(progress.current_size, progress.total_size);
        svcSleepThread(50'000'000);
    }

    pbox->NewTransfer("Applying system update...");
    return amssuApplyPreparedUpdate();
}

Result RequestFirmwareReboot() {
    Result rc = spsmInitialize();
    log_write("firmware: spsm initialize result: 0x%X\n", rc);
    if (R_FAILED(rc)) return rc;

    rc = spsmShutdown(true);
    log_write("firmware: spsm reboot result: 0x%X\n", rc);
    if (R_SUCCEEDED(rc)) {
        while (true) svcSleepThread(86400000000000ULL);
    }

    spsmExit();
    return rc;
}

std::string GetFirmwareTargetName() {
    bool emummc = false;
    Result rc = splInitialize();
    if (R_SUCCEEDED(rc)) {
        u64 value{};
        if (R_SUCCEEDED(splGetConfig((SplConfigItem)65007, &value))) emummc = value != 0;
        splExit();
    }
    return emummc ? "emuMMC" : "sysMMC";
}

struct LocalFirmwarePicker final : filebrowser::Base {
    using Callback = std::function<void(const fs::FsPath& path)>;
    using CancelCallback = std::function<void()>;

    explicit LocalFirmwarePicker(const Callback& callback, const CancelCallback& cancel_callback = [](){})
    : Base{MenuFlag_None, filebrowser::FsOption_Picker}
    , m_callback{callback}
    , m_cancel_callback{cancel_callback} {
        SetTitle("Select Firmware Folder"_i18n);
        SetAction(Button::X, Action{"Select"_i18n, [this](){
            SelectCurrentFolder();
        }});
        SetAction(Button::B, Action{"Back"_i18n, [this](){
            m_cancel_callback();
            SetPop();
        }});
    }

private:
    void OnClick(filebrowser::FsView* view, const filebrowser::FsEntry& fs_entry, const filebrowser::FileEntry& entry, const fs::FsPath& path) override {
        if (entry.type == FsDirEntryType_Dir) {
            m_callback(path);
            SetPop();
            return;
        }

        App::Push<ErrorBox>(0x1, "Please select a folder containing extracted firmware files.");
    }

    void SelectCurrentFolder() {
        const auto path = view->m_path;
        if (path.empty()) {
            App::Push<ErrorBox>(0x1, "Please select a folder containing extracted firmware files.");
            return;
        }
        m_callback(path);
        SetPop();
    }

private:
    const Callback m_callback;
    const CancelCallback m_cancel_callback;
};

void from_json(yyjson_val* json, FirmwareEntry& e) {
    JSON_OBJ_ITR(
        JSON_SET_STR(tag_name);
        JSON_SET_STR(name);
        JSON_SET_STR(published_at);
        JSON_SET_BOOL(prerelease);

        case cexprHash("assets"): {
            if (yyjson_is_arr(val)) {
                size_t idx, max;
                yyjson_val* hit;
                yyjson_arr_foreach(val, idx, max, hit) {
                    if (!yyjson_is_obj(hit)) continue;

                    auto name_val = yyjson_obj_get(hit, "name");
                    auto url_val = yyjson_obj_get(hit, "browser_download_url");
                    auto size_val = yyjson_obj_get(hit, "size");

                    if (name_val && url_val) {
                        const char* name_str = yyjson_get_str(name_val);
                        if (name_str && strstr(name_str, ".zip")) {
                            e.asset_name = name_str;
                            e.download_url = yyjson_get_str(url_val);
                            if (size_val) {
                                e.size = yyjson_get_uint(size_val);
                            }
                            break;
                        }
                    }
                }
            }
        } break;
    );
}

void from_json(const fs::FsPath& path, std::vector<FirmwareEntry>& entries) {
    JSON_INIT_VEC_FILE(path, nullptr, nullptr);
    if (yyjson_is_arr(json)) {
        JSON_ARR_ITR(entries);
    }
}

void from_json(yyjson_val* json, FuseEntry& e) {
    JSON_OBJ_ITR(
        JSON_SET_STR(version);
        JSON_SET_UINT(fuses_production);
    );
}

void from_json(const fs::FsPath& path, std::vector<FuseEntry>& entries) {
    JSON_INIT_VEC_FILE(path, nullptr, nullptr);
    // Get the "data" array from the JSON
    auto data_val = yyjson_obj_get(json, "data");
    if (data_val && yyjson_is_arr(data_val)) {
        json = data_val;
        JSON_ARR_ITR(entries);
    }
}

// Parse version string into components for comparison
std::vector<int> parseVersion(const std::string& version) {
    std::vector<int> parts;
    std::stringstream ss(version);
    std::string segment;

    while (std::getline(ss, segment, '.')) {
        if (segment.empty()) continue;
        // Extract numeric part only using strtol (no exceptions)
        char* end = nullptr;
        long part = std::strtol(segment.c_str(), &end, 10);
        if (end != segment.c_str()) {
            parts.push_back(static_cast<int>(part));
        } else {
            break;
        }
    }

    return parts;
}

// Compare versions: returns true if target < current (downgrade)
bool isVersionLower(const std::string& target, const std::string& current) {
    auto target_parts = parseVersion(target);
    auto current_parts = parseVersion(current);

    size_t max_len = std::max(target_parts.size(), current_parts.size());

    for (size_t i = 0; i < max_len; i++) {
        int t = (i < target_parts.size()) ? target_parts[i] : 0;
        int c = (i < current_parts.size()) ? current_parts[i] : 0;

        if (t < c) return true;
        if (t > c) return false;
    }

    return false;
}

bool isVersionNewer(const std::string& target, const std::string& current) {
    return isVersionLower(current, target);
}

std::string ExtractFirmwareVersion(const std::string& text) {
    for (size_t i = 0; i < text.size(); i++) {
        if (!std::isdigit(static_cast<unsigned char>(text[i]))) {
            continue;
        }

        size_t end = i;
        while (end < text.size() &&
               (std::isdigit(static_cast<unsigned char>(text[end])) || text[end] == '.')) {
            end++;
        }

        std::string version = text.substr(i, end - i);
        if (version.find('.') != std::string::npos) {
            return version;
        }
        i = end;
    }

    return "";
}

std::string ExtractSupportedFirmware(const std::string& body) {
    std::istringstream stream(body);
    std::string line;

    while (std::getline(stream, line)) {
        auto lowered = line;
        std::transform(lowered.begin(), lowered.end(), lowered.begin(),
            [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

        if (lowered.find("supported firmware") == std::string::npos) {
            continue;
        }

        const auto version = ExtractFirmwareVersion(line);
        if (!version.empty()) {
            return version;
        }
    }

    return "";
}

bool ReadInstalledHatsSupport(HatsSupportInfo* out) {
    FILE* file = std::fopen("/HATS_VERSION.txt", "r");
    if (!file) {
        return false;
    }

    std::string body;
    char line[512];
    while (std::fgets(line, sizeof(line), file)) {
        body += line;
    }
    std::fclose(file);

    out->supported_firmware = ExtractSupportedFirmware(body);
    if (out->supported_firmware.empty()) {
        return false;
    }

    out->release_name = sphaira::hats::getHatsVersion();
    return true;
}

Result FetchLatestHatsSupport(ProgressBox* pbox, HatsSupportInfo* out) {
    pbox->NewTransfer("Checking installed HATS support...");
    if (ReadInstalledHatsSupport(out)) {
        return 0;
    }

    auto app = App::GetApp();
    const std::string pack_url = app->m_pack_url.Get();

    pbox->NewTransfer("Checking latest HATS support...");
    const auto result = curl::Api().ToFile(
        curl::Url{pack_url},
        curl::Path{HATS_RELEASES_CACHE},
        curl::Header{
            {"Accept", "application/vnd.github+json"},
        }
    );
    R_UNLESS(result.success, 0x1);

    auto doc = yyjson_read_file(result.path.s, YYJSON_READ_NOFLAG, nullptr, nullptr);
    R_UNLESS(doc, 0x1);
    ON_SCOPE_EXIT(yyjson_doc_free(doc));

    auto root = yyjson_doc_get_root(doc);
    R_UNLESS(root && (yyjson_is_arr(root) || yyjson_is_obj(root)), 0x1);

    auto release = yyjson_is_arr(root) ? yyjson_arr_get(root, 0) : root;
    R_UNLESS(release && yyjson_is_obj(release), 0x1);

    const char* name = nullptr;
    if (auto name_val = yyjson_obj_get(release, "name")) {
        name = yyjson_get_str(name_val);
    }
    if ((!name || !*name)) {
        if (auto tag_val = yyjson_obj_get(release, "tag_name")) {
            name = yyjson_get_str(tag_val);
        }
    }

    const char* body = nullptr;
    if (auto body_val = yyjson_obj_get(release, "body")) {
        body = yyjson_get_str(body_val);
    }

    out->release_name = name ? name : "latest HATS";
    out->supported_firmware = body ? ExtractSupportedFirmware(body) : "";
    R_UNLESS(!out->supported_firmware.empty(), 0x1);

    return 0;
}

auto DownloadAndExtract(ProgressBox* pbox, const FirmwareEntry& release) -> Result {
    fs::FsNativeSd fs;
    Result fs_result = fs.GetFsOpenResult();
    log_write("firmware: FsNativeSd initialization result: 0x%X\n", fs_result);
    R_TRY(fs_result);

    // Clean up firmware directory if it exists, then recreate it
    log_write("firmware: cleaning firmware directory: %s\n", FIRMWARE_DEST);
    if (fs.DirExists(FIRMWARE_DEST)) {
        Result rc = fs.DeleteDirectoryRecursively(FIRMWARE_DEST);
        if (R_FAILED(rc)) {
            log_write("firmware: warning - failed to delete firmware directory: 0x%X\n", rc);
            // Continue anyway, we'll try to extract over it
        } else {
            log_write("firmware: successfully deleted firmware directory\n");
        }
    }
    fs.CreateDirectoryRecursively(FIRMWARE_DEST);

    // Ensure cache directory exists
    log_write("firmware: creating cache directory %s\n", CACHE_PATH);
    bool cache_created = fs.CreateDirectoryRecursively(CACHE_PATH);
    log_write("firmware: cache directory creation: %s\n", cache_created ? "success" : "failed");

    // Clean up any existing temp file
    if (fs.FileExists(DOWNLOAD_TEMP)) {
        log_write("firmware: deleting existing temp file %s\n", DOWNLOAD_TEMP);
        Result del_result = fs.DeleteFile(DOWNLOAD_TEMP);
        log_write("firmware: temp file deletion result: 0x%X\n", del_result);
    }

    // Download the ZIP
    if (!pbox->ShouldExit()) {
        pbox->NewTransfer("Downloading " + release.asset_name);
        log_write("firmware: starting download of %s\n", release.download_url.c_str());
        log_write("firmware: release asset: %s (size: %zu bytes)\n",
                  release.asset_name.c_str(), release.size);

        const auto result = curl::Api().ToFile(
            curl::Url{release.download_url},
            curl::Path{DOWNLOAD_TEMP},
            curl::OnProgress{pbox->OnDownloadProgressCallback()}
        );

        if (!result.success) {
            log_write("firmware: download failed!\n");
            R_UNLESS(result.success, 0x1);
        }

        // Verify downloaded file exists
        bool download_exists = fs.FileExists(DOWNLOAD_TEMP);
        log_write("firmware: download completed, file exists: %s\n", download_exists ? "yes" : "no");
    }

    // Extract to /firmware
    if (!pbox->ShouldExit()) {
        pbox->NewTransfer("Extracting to /firmware...");
        log_write("firmware: starting extraction to %s\n", FIRMWARE_DEST);

        Result extract_result = thread::TransferUnzipAll(pbox, DOWNLOAD_TEMP, &fs, FIRMWARE_DEST);
        log_write("firmware: extraction result: 0x%X\n", extract_result);

        if (R_FAILED(extract_result)) {
            log_write("firmware: extraction failed!\n");
            return extract_result;
        }

        // Commit file system changes
        log_write("firmware: committing file system changes\n");
        Result commit_result = fs.Commit();
        log_write("firmware: commit result: 0x%X\n", commit_result);
        R_TRY(commit_result);
    }

    // Clean up temp file
    log_write("firmware: cleaning up temp file %s\n", DOWNLOAD_TEMP);
    Result cleanup_result = fs.DeleteFile(DOWNLOAD_TEMP);
    log_write("firmware: temp file cleanup result: 0x%X\n", cleanup_result);

    log_write("firmware: extraction complete\n");
    return 0;
}

} // namespace

FirmwareMenu::FirmwareMenu(bool open_local_picker) : MenuBase{"Firmware Releases", MenuFlag_None}
, m_open_local_picker{open_local_picker}
, m_local_only{open_local_picker} {
    fs::FsNativeSd().CreateDirectoryRecursively(CACHE_PATH);

    m_current_firmware = sphaira::hats::getSystemFirmware();

    this->SetActions(
        std::make_pair(Button::A, Action{"Download"_i18n, [this](){
            if (!m_releases.empty() && !m_loading) {
                DownloadFirmware();
            }
        }}),
        std::make_pair(Button::B, Action{"Back"_i18n, [this](){
            SetPop();
        }}),
        std::make_pair(Button::X, Action{"Refresh"_i18n, [this](){
            m_loaded = false;
            FetchReleases();
        }}),
        std::make_pair(Button::Y, Action{"Local"_i18n, [this](){
            SelectLocalFirmware();
        }})
    );

    const Vec4 v{75, GetY() + 1.f + 42.f, 1220.f - 150.f, 60.f};
    m_list = std::make_unique<List>(1, 8, m_pos, v);
    m_list->SetLayout(List::Layout::GRID);
}

FirmwareMenu::~FirmwareMenu() {
}

void FirmwareMenu::Update(Controller* controller, TouchInfo* touch) {
    MenuBase::Update(controller, touch);

    if (!m_releases.empty()) {
        m_list->OnUpdate(controller, touch, m_index, m_releases.size(), [this](bool touch, auto i) {
            if (touch && m_index == i) {
                FireAction(Button::A);
            } else {
                App::PlaySoundEffect(SoundEffect::Focus);
                SetIndex(i);
            }
        });
    }
}

void FirmwareMenu::Draw(NVGcontext* vg, Theme* theme) {
    MenuBase::Draw(vg, theme);

    // Draw current firmware info
    if (m_current_fuse_count >= 0) {
        gfx::drawTextArgs(vg, 80.f, GetY() + 10.f, 18.f,
            NVG_ALIGN_LEFT | NVG_ALIGN_TOP,
            theme->GetColour(ThemeEntryID_TEXT_INFO),
            "Current Firmware: %s | Fuses: %d", m_current_firmware.c_str(), m_current_fuse_count);
    } else {
        gfx::drawTextArgs(vg, 80.f, GetY() + 10.f, 18.f,
            NVG_ALIGN_LEFT | NVG_ALIGN_TOP,
            theme->GetColour(ThemeEntryID_TEXT_INFO),
            "Current Firmware: %s", m_current_firmware.c_str());
    }

    if (m_loading) {
        gfx::drawTextArgs(vg, SCREEN_WIDTH / 2.f, SCREEN_HEIGHT / 2.f, 24.f,
            NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE,
            theme->GetColour(ThemeEntryID_TEXT_INFO),
            "Loading releases...");
        return;
    }

    if (!m_error_message.empty()) {
        gfx::drawTextArgs(vg, SCREEN_WIDTH / 2.f, SCREEN_HEIGHT / 2.f, 24.f,
            NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE,
            theme->GetColour(ThemeEntryID_ERROR),
            "%s", m_error_message.c_str());
        return;
    }

    if (m_releases.empty()) {
        gfx::drawTextArgs(vg, SCREEN_WIDTH / 2.f, SCREEN_HEIGHT / 2.f, 24.f,
            NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE,
            theme->GetColour(ThemeEntryID_TEXT_INFO),
            "No releases found");
        return;
    }

    constexpr float text_xoffset{15.f};

    m_list->Draw(vg, theme, m_releases.size(), [this](auto* vg, auto* theme, auto& v, auto i) {
        const auto& [x, y, w, h] = v;
        const auto& release = m_releases[i];

        auto text_id = ThemeEntryID_TEXT;
        if (m_index == i) {
            text_id = ThemeEntryID_TEXT_SELECTED;
            gfx::drawRectOutline(vg, theme, 4.f, v);
        } else {
            if (i != m_releases.size() - 1) {
                gfx::drawRect(vg, x, y + h, w, 1.f, theme->GetColour(ThemeEntryID_LINE_SEPARATOR));
            }
        }

        // Format date
        std::string date = release.published_at.substr(0, 10);

        // Display name - typically the firmware version
        std::string display_name = release.name.empty() ? release.tag_name : release.name;
        if (release.prerelease) {
            display_name += " (Pre-Release)";
        }

        // Check if this would be a downgrade
        bool is_downgrade = IsDowngrade(release.tag_name);
        if (is_downgrade) {
            display_name += " [DOWNGRADE]";
        }

        auto name_color = is_downgrade ? ThemeEntryID_ERROR : text_id;

        gfx::drawTextArgs(vg, x + text_xoffset, y + h / 2.f, 20.f,
            NVG_ALIGN_LEFT | NVG_ALIGN_MIDDLE,
            theme->GetColour(name_color),
            "[%s] %s", date.c_str(), display_name.c_str());

        // Fuse count and size on the right
        float right_x = x + w - text_xoffset;
        if (release.size > 0) {
            float size_mb = release.size / 1024.0f / 1024.0f;
            gfx::drawTextArgs(vg, right_x, y + h / 2.f, 16.f,
                NVG_ALIGN_RIGHT | NVG_ALIGN_MIDDLE,
                theme->GetColour(ThemeEntryID_TEXT_INFO),
                "%.1f MB", size_mb);
        }

        // Show fuse count if available, otherwise show ?
        auto fuse_color = (is_downgrade) ? ThemeEntryID_ERROR : ThemeEntryID_TEXT_INFO;
        if (release.fuse_count >= 0) {
            gfx::drawTextArgs(vg, right_x - 100.f, y + h / 2.f, 16.f,
                NVG_ALIGN_RIGHT | NVG_ALIGN_MIDDLE,
                theme->GetColour(fuse_color),
                "Fuses: %d", release.fuse_count);
        } else {
            gfx::drawTextArgs(vg, right_x - 100.f, y + h / 2.f, 16.f,
                NVG_ALIGN_RIGHT | NVG_ALIGN_MIDDLE,
                theme->GetColour(ThemeEntryID_TEXT_INFO),
                "Fuses: ?");
        }
    });
}

void FirmwareMenu::OnFocusGained() {
    MenuBase::OnFocusGained();

    if (m_open_local_picker) {
        m_open_local_picker = false;
        SelectLocalFirmware();
        return;
    }

    if (m_local_only) {
        if (!m_local_selection_started) {
            SetPop();
        }
        return;
    }

    if (!m_loaded && !m_loading) {
        FetchReleases();
    }
    // Always try to fetch fuses (non-fatal if fails)
    FetchFuses();
}

void FirmwareMenu::SetIndex(s64 index) {
    m_index = index;
    if (!m_index) {
        m_list->SetYoff(0);
    }
    UpdateSubheading();
}

void FirmwareMenu::FetchReleases() {
    m_loading = true;
    m_error_message.clear();
    m_releases.clear();

    // Get firmware URL from config
    auto app = App::GetApp();
    const std::string firmware_url = app->m_firmware_url.Get();

    curl::Api().ToFileAsync(
        curl::Url{firmware_url},
        curl::Path{RELEASES_CACHE},
        curl::Flags{curl::Flag_Cache},
        curl::StopToken{this->GetToken()},
        curl::Header{
            {"Accept", "application/vnd.github+json"},
        },
        curl::OnComplete{[this](auto& result) {
            m_loading = false;
            m_loaded = true;

            if (!result.success) {
                m_error_message = "Failed to fetch releases. Check your internet connection.";
                log_write("firmware: failed to fetch releases\n");
                App::Push<OptionBox>(
                    "Failed to fetch firmware releases.\n\nUse a local extracted firmware folder instead?",
                    "Cancel"_i18n, "Local Folder"_i18n, 1,
                    [this](auto op_index) {
                        if (op_index && *op_index == 1) {
                            SelectLocalFirmware();
                        }
                    });
                return false;
            }

            from_json(result.path, m_releases);

            // Populate fuse counts for releases (if fuse data is already loaded)
            for (auto& release : m_releases) {
                release.fuse_count = GetFuseCount(release.tag_name);
            }

            if (m_releases.empty()) {
                m_error_message = "No releases found.";
            } else {
                log_write("firmware: loaded %zu releases\n", m_releases.size());
                SetIndex(0);
            }

            return true;
        }}
    );
}

void FirmwareMenu::FetchFuses() {
    // Check if already loaded
    if (m_fuses_loaded) {
        return;
    }

    curl::Api().ToFileAsync(
        curl::Url{FUSES_URL},
        curl::Path{FUSES_CACHE},
        curl::Flags{curl::Flag_Cache},
        curl::StopToken{this->GetToken()},
        curl::OnComplete{[this](auto& result) {
            if (!result.success) {
                log_write("firmware: failed to fetch fuses.json\n");
                // Non-fatal, continue without fuse data
                return false;
            }

            std::vector<FuseEntry> fuse_entries;
            from_json(result.path, fuse_entries);

            // Build the fuse map
            m_fuse_map.clear();
            for (const auto& entry : fuse_entries) {
                // A null fuse count (firmware published before Switchbrew lists it)
                // parses as 0. Leave it out so it stays "unknown" instead of 0.
                if (entry.fuses_production == 0) {
                    continue;
                }
                m_fuse_map[entry.version] = static_cast<int>(entry.fuses_production);
            }

            m_fuses_loaded = true;
            log_write("firmware: loaded %zu fuse entries\n", m_fuse_map.size());

            // Get current firmware's fuse count
            m_current_fuse_count = GetFuseCount(m_current_firmware);
            log_write("firmware: current firmware %s has %d fuses\n",
                      m_current_firmware.c_str(), m_current_fuse_count);

            // Update releases with fuse counts
            for (auto& release : m_releases) {
                release.fuse_count = GetFuseCount(release.tag_name);
            }

            return true;
        }}
    );
}

int FirmwareMenu::GetFuseCount(const std::string& version) {
    auto it = m_fuse_map.find(version);
    if (it != m_fuse_map.end()) {
        return it->second;
    }
    return -1; // Unknown
}

void FirmwareMenu::DownloadFirmware() {
    if (m_releases.empty() || m_index >= (s64)m_releases.size()) {
        return;
    }

    const auto& release = m_releases[m_index];
    std::string display_name = release.name.empty() ? release.tag_name : release.name;

    // A valid /firmware directory can be reused, including after rebooting
    // from sysMMC into emuMMC. Avoid downloading the same package twice.
    fs::FsNativeSd fs;
    if (fs.DirExists(FIRMWARE_DEST)) {
        CheckCachedFirmware(release, display_name);
        return;
    }

    const bool is_downgrade = IsDowngrade(release.tag_name);
    const bool has_different_fuse_count = HasDifferentFuseCount(release.tag_name);

    std::string message = "Download firmware " + display_name + "?\n\n";
    message += "Firmware will be extracted to /firmware.";
    if (has_different_fuse_count) {
        message = is_downgrade ? "WARNING: This is a DOWNGRADE!\n\n" : "WARNING: Firmware fuse count differs!\n\n";
        message += "Current: " + m_current_firmware + "\n";
        message += "Target: " + release.tag_name + "\n\n";
        message += "Download firmware " + display_name + "?\n\n";
        message += "Firmware will be extracted to /firmware.";
    }

    App::Push<OptionBox>(
        message,
        "Cancel"_i18n, is_downgrade ? "Downgrade" : "Download", 1,
        [this, release, display_name](auto op_index) {
            if (!op_index || *op_index != 1) {
                return;
            }

            CheckHatsFirmwareSupport(release.tag_name, [this, release, display_name]() {
                App::Push<ProgressBox>(0, "Downloading"_i18n, display_name,
                    [release](auto pbox) -> Result {
                        return DownloadAndExtract(pbox, release);
                    },
                    [this, display_name](Result rc) {
                        if (R_SUCCEEDED(rc)) {
                            PromptInstallFirmware(display_name, FIRMWARE_DEST, true);
                        } else {
                            App::Push<ErrorBox>(rc, "Failed to download " + display_name);
                        }
                    }
                );
            });
        }
    );
}

void FirmwareMenu::CheckCachedFirmware(const FirmwareEntry& release, const std::string& display_name) {
    auto validation = std::make_shared<FirmwareValidation>();
    App::Push<ProgressBox>(0, "Validating"_i18n, "Cached firmware",
        [validation](auto pbox) -> Result {
            pbox->NewTransfer("Checking /firmware...");
            return ValidateFirmware(validation.get(), FIRMWARE_DEST);
        },
        [this, release, display_name, validation](Result rc) {
            if (R_SUCCEEDED(rc)) {
                const auto cached_version = FormatFirmwareVersion(validation->info.version);
                std::string message = "Valid cached firmware " + cached_version + " found.\n\n";
                message += "Install it on " + GetFirmwareTargetName() + " without downloading again?";
                App::Push<OptionBox>(message, "Download Selected"_i18n, "Install Cached"_i18n, 1,
                    [this, release, display_name, cached_version](auto op_index) {
                        if (!op_index) return;
                        if (*op_index == 1) {
                            PromptInstallFirmware(cached_version);
                        } else {
                            // Remove only the extracted cache; DownloadAndExtract recreates it.
                            fs::FsNativeSd().DeleteDirectoryRecursively(FIRMWARE_DEST);
                            DownloadFirmware();
                        }
                    });
            } else {
                log_write("firmware: cached firmware validation failed: 0x%X\n", rc);
                App::Push<OptionBox>(
                    "The cached firmware is incomplete or invalid.\n\nDownload " + display_name + " again?",
                    "Cancel"_i18n, "Redownload"_i18n, 1,
                    [this](auto op_index) {
                        if (op_index && *op_index == 1) {
                            fs::FsNativeSd().DeleteDirectoryRecursively(FIRMWARE_DEST);
                            DownloadFirmware();
                        }
                    });
            }
        });
}

void FirmwareMenu::SelectLocalFirmware() {
    App::Push<LocalFirmwarePicker>(
        [this](const fs::FsPath& path) {
            m_local_selection_started = true;
            UseLocalFirmware(path);
        },
        [this]() {
            OnLocalFirmwareCancelled();
        });
}

void FirmwareMenu::OnLocalFirmwareCancelled() {
    if (m_local_only) {
        SetPop();
    }
}

void FirmwareMenu::UseLocalFirmware(const fs::FsPath& path) {
    auto validation = std::make_shared<FirmwareValidation>();
    App::Push<ProgressBox>(0, "Validating"_i18n, "Local firmware",
        [validation, path](auto pbox) -> Result {
            pbox->NewTransfer("Checking selected folder...");
            return ValidateFirmware(validation.get(), path);
        },
        [this, path, validation](Result rc) {
            if (R_FAILED(rc)) {
                App::Push<ErrorBox>(rc, "Selected folder is not valid firmware");
                return;
            }

            PromptInstallFirmware(FormatFirmwareVersion(validation->info.version), path);
        });
}

void FirmwareMenu::PromptInstallFirmware(const std::string& display_name, const fs::FsPath& path, bool skip_hats_check) {
    auto validation = std::make_shared<FirmwareValidation>();
    App::Push<ProgressBox>(0, "Validating"_i18n, display_name,
        [validation, path](auto pbox) -> Result {
            pbox->NewTransfer("Validating firmware contents...");
            return ValidateFirmware(validation.get(), path);
        },
        [this, display_name, path, validation, skip_hats_check](Result rc) {
            if (R_FAILED(rc)) {
                App::Push<ErrorBox>(rc, "Firmware validation failed");
                return;
            }

            const auto version = FormatFirmwareVersion(validation->info.version);
            if (!validation->info.exfat_supported) {
                App::Push<ErrorBox>(0x1, "This firmware does not support exFAT");
                return;
            }
            if (R_FAILED(validation->validation.exfat_result)) {
                App::Push<ErrorBox>(validation->validation.exfat_result, "exFAT firmware is missing or corrupt");
                return;
            }

            const auto exit_local_only = [this]() {
                if (m_local_only) {
                    SetPop();
                }
            };

            const auto show_install_prompt = [this, display_name, path, version]() {
                std::string message = "Install firmware " + version + " on " + GetFirmwareTargetName() + "?\n\n";
                if (HasDifferentFuseCount(version)) {
                    message = IsDowngrade(version) ? "WARNING: This is a DOWNGRADE!\n\n" : "WARNING: Firmware fuse count differs!\n\n";
                    message += "Current: " + m_current_firmware + "\n";
                    message += "Target: " + version + "\n\n";
                    message += "Install firmware " + version + " on " + GetFirmwareTargetName() + "?\n\n";
                }
                message += "exFAT support\n";
                message += "Do not power off the console during installation.";
                App::Push<OptionBox>(message, "Cancel"_i18n, "Install"_i18n, 1,
                    [this, display_name, path](auto op_index) {
                        if (op_index && *op_index == 1) {
                            m_local_only = false;
                            m_local_selection_started = false;
                            InstallFirmware(display_name, path);
                        } else if (m_local_only) {
                            SetPop();
                        }
                    });
            };

            if (skip_hats_check) {
                show_install_prompt();
            } else {
                CheckHatsFirmwareSupport(version, show_install_prompt, exit_local_only);
            }
        });
}

void FirmwareMenu::CheckHatsFirmwareSupport(const std::string& target_version, const std::function<void()>& callback, const std::function<void()>& cancel_callback) {
    auto support = std::make_shared<HatsSupportInfo>();
    App::Push<ProgressBox>(0, "Checking"_i18n, "HATS compatibility",
        [target_version, support](auto pbox) -> Result {
            R_TRY(FetchLatestHatsSupport(pbox, support.get()));
            if (!isVersionNewer(target_version, support->supported_firmware)) {
                pbox->NewTransfer("HATS compatibility verified: up to " + support->supported_firmware);
                svcSleepThread(1'000'000'000);
            }
            return 0;
        },
        [target_version, callback, cancel_callback, support](Result rc) {
            if (R_FAILED(rc)) {
                std::string message = "Cannot verify HATS support for firmware " + target_version + ".\n";
                message += "Offline support data is missing from HATS_VERSION.txt.\n";
                message += "Connect to GitHub or update HATS before continuing.";
                App::Push<OptionBox>(message, "Cancel"_i18n, "Continue"_i18n, 0,
                    [callback, cancel_callback](auto op_index) {
                        if (op_index && *op_index == 1) {
                            callback();
                        } else {
                            cancel_callback();
                        }
                    });
                return;
            }

            if (!isVersionNewer(target_version, support->supported_firmware)) {
                callback();
                return;
            }

            std::string message = "Latest HATS supports firmware up to " + support->supported_firmware + ".\n\n";
            message += "Firmware " + target_version + " may not be supported yet.\n";
            message += "Continue only if you accept the risk.";
            App::Push<OptionBox>(message, "Cancel"_i18n, "Force"_i18n, 0,
                [callback, cancel_callback](auto op_index) {
                    if (op_index && *op_index == 1) {
                        callback();
                    } else {
                        cancel_callback();
                    }
                });
        });
}

void FirmwareMenu::InstallFirmware(const std::string& display_name, const fs::FsPath& path) {
    App::Push<ProgressBox>(0, "Updating Firmware"_i18n, display_name,
        [path](auto pbox) -> Result {
            FirmwareValidation validation{};
            R_TRY(ValidateFirmware(&validation, path));
            R_UNLESS(validation.info.exfat_supported, 0x1);
            R_TRY(validation.validation.exfat_result);
            return InstallValidatedFirmware(pbox, path);
        },
        [](Result rc) {
            if (R_FAILED(rc)) {
                App::Push<ErrorBox>(rc, "Firmware update failed");
                return;
            }
            App::Push<OptionBox>(
                "Firmware update applied successfully.\n\nReboot now?",
                "Later"_i18n, "Reboot"_i18n, 1,
                [](auto op_index) {
                    if (op_index && *op_index == 1) {
                        const Result rc = RequestFirmwareReboot();
                        App::Push<ErrorBox>(rc, "Failed to reboot after firmware update");
                    }
                });
        }, false);
}

void FirmwareMenu::UpdateSubheading() {
    const auto index = m_releases.empty() ? 0 : m_index + 1;
    this->SetSubHeading(std::to_string(index) + " / " + std::to_string(m_releases.size()));
}

bool FirmwareMenu::IsDowngrade(const std::string& target_version) {
    // Use fuse-based comparison if available
    if (m_current_fuse_count >= 0) {
        int target_fuses = GetFuseCount(target_version);
        if (target_fuses >= 0) {
            // Downgrade if target requires fewer fuses than current
            return target_fuses < m_current_fuse_count;
        }
    }
    // Fallback to version comparison if fuse data not available
    return isVersionLower(target_version, m_current_firmware);
}

bool FirmwareMenu::HasDifferentFuseCount(const std::string& target_version) {
    if (m_current_fuse_count < 0) {
        return IsDowngrade(target_version);
    }

    const int target_fuses = GetFuseCount(target_version);
    if (target_fuses < 0) {
        return IsDowngrade(target_version);
    }

    return target_fuses != m_current_fuse_count;
}

} // namespace sphaira::ui::menu::hats
