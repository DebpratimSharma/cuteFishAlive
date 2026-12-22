// SPDX-FileCopyrightText: 2026 DebpratimSharma
// SPDX-License-Identifier: MIT

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include "ui/application.h"
#include "ui/button.h"
#include "ui/label.h"
#include "ui/layout.h"
#include "ui/painter.h"
#include "ui/path.h"
#include "ui/slider.h"
#include "ui/switch.h"
#include "ui/theme.h"
#include "ui/view.h"
#include "ui/window.h"
#include "ui/window_header.h"

extern "C" {
#include "../daemon/config.h"
}

namespace fs = std::filesystem;
using namespace cutefish::ui;

namespace {

constexpr const char* kDaemonName = "cutefish-cornersd";
constexpr const char* kPatchHelperName = "cutefish-corners-patch";
constexpr const char* kPatchLibName = "libcutefish-corners-overview.so";
constexpr const char* kAutostartFilename = "cutefish-cornersd.desktop";

std::string findSiblingFile(const std::string& relFromBin, const char* fallback)
{
    std::error_code ec;
    fs::path self = fs::read_symlink("/proc/self/exe", ec);
    if (!ec) {
        fs::path cand = self.parent_path() / relFromBin;
        if (fs::exists(cand, ec))
            return cand.string();
    }
    const char* home = getenv("HOME");
    if (home && home[0]) {
        fs::path local = fs::path(home) / ".local" / "bin" / relFromBin;
        if (fs::exists(local, ec))
            return local.string();
    }
    return fallback;
}

std::string findPatchHelper()
{
    return findSiblingFile(kPatchHelperName, kPatchHelperName);
}

std::string findPatchLib()
{
    std::error_code ec;
    fs::path self = fs::read_symlink("/proc/self/exe", ec);
    if (!ec) {
        fs::path beside = self.parent_path() / kPatchLibName;
        if (fs::exists(beside, ec))
            return beside.string();
        fs::path lib = self.parent_path().parent_path() / "lib" / "cutefish-corners" / kPatchLibName;
        if (fs::exists(lib, ec))
            return lib.string();
    }
    const char* home = getenv("HOME");
    if (home && home[0]) {
        fs::path local = fs::path(home) / ".local" / "lib" / "cutefish-corners" / kPatchLibName;
        if (fs::exists(local, ec))
            return local.string();
    }
    return {};
}

std::string runCommandOutput(const std::vector<std::string>& args, int* exitCode = nullptr)
{
    int fds[2];
    if (pipe(fds) != 0) {
        if (exitCode)
            *exitCode = -1;
        return {};
    }

    pid_t pid = fork();
    if (pid == 0) {
        close(fds[0]);
        dup2(fds[1], STDOUT_FILENO);
        dup2(fds[1], STDERR_FILENO);
        close(fds[1]);
        std::vector<char*> argv;
        argv.reserve(args.size() + 1);
        for (const auto& a : args)
            argv.push_back(const_cast<char*>(a.c_str()));
        argv.push_back(nullptr);
        execvp(argv[0], argv.data());
        _exit(127);
    }
    close(fds[1]);
    std::string out;
    char buf[256];
    ssize_t n;
    while ((n = read(fds[0], buf, sizeof(buf))) > 0)
        out.append(buf, static_cast<size_t>(n));
    close(fds[0]);

    int status = 0;
    if (pid > 0)
        waitpid(pid, &status, 0);
    if (exitCode)
        *exitCode = WIFEXITED(status) ? WEXITSTATUS(status) : -1;

    while (!out.empty() && (out.back() == '\n' || out.back() == '\r' || out.back() == ' '))
        out.pop_back();
    return out;
}

std::string queryPatchStatus()
{
    int rc = 0;
    std::string out = runCommandOutput({findPatchHelper(), "status"}, &rc);
    if (rc != 0 || out.empty())
        return "disabled";
    return out;
}

std::string patchStatusSubtitle(const std::string& status)
{
    if (status == "active")
        return "Active — survives Cutefish updates";
    if (status == "pending")
        return "Enabled — sign out and back in to apply";
    if (status.rfind("error:", 0) == 0)
        return "Signature mismatch — compositor left unchanged";
    return "Show corners on Super+Tab (update-proof)";
}

std::string findDaemonBinary()
{
    std::error_code ec;
    // Next to the GUI binary (works both from build/ and ~/.local/bin)
    fs::path self = fs::read_symlink("/proc/self/exe", ec);
    if (!ec) {
        fs::path beside = self.parent_path() / kDaemonName;
        if (fs::exists(beside, ec) && access(beside.c_str(), X_OK) == 0)
            return beside.string();
    }
    const char* home = getenv("HOME");
    if (home && home[0]) {
        fs::path local = fs::path(home) / ".local" / "bin" / kDaemonName;
        if (fs::exists(local, ec) && access(local.c_str(), X_OK) == 0)
            return local.string();
    }
    return kDaemonName;
}

fs::path autostartPath()
{
    const char* xdg = getenv("XDG_CONFIG_HOME");
    if (xdg && xdg[0] == '/')
        return fs::path(xdg) / "autostart" / kAutostartFilename;
    const char* home = getenv("HOME");
    return fs::path(home && home[0] ? home : ".") / ".config" / "autostart" / kAutostartFilename;
}

bool isAutostartEnabled()
{
    std::error_code ec;
    fs::path p = autostartPath();
    if (!fs::exists(p, ec))
        return false;
    std::ifstream in(p);
    std::string line;
    while (std::getline(in, line)) {
        if (line.find("Hidden=true") != std::string::npos)
            return false;
    }
    return true;
}

bool setAutostartEnabled(bool enable)
{
    fs::path p = autostartPath();
    std::error_code ec;
    if (!enable) {
        fs::remove(p, ec);
        return !ec;
    }
    fs::create_directories(p.parent_path(), ec);
    std::ofstream out(p, std::ios::trunc);
    if (!out.is_open())
        return false;
    out << "[Desktop Entry]\n"
        << "Type=Application\n"
        << "Name=Cutefish Corners Daemon\n"
        << "Comment=Draws lightweight native squircle rounded display corners\n"
        << "Exec=" << findDaemonBinary() << "\n"
        << "Terminal=false\n"
        << "NoDisplay=true\n"
        << "X-GNOME-Autostart-enabled=true\n"
        << "X-Cutefish-Autostart-enabled=true\n";
    return out.good();
}

std::string sendDaemonCommand(const std::string& cmd)
{
    char path[256];
    if (cf_socket_path(path, sizeof(path)) < 0)
        return {};

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return {};

    struct sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(addr.sun_path)) {
        close(fd);
        return {};
    }
    strcpy(addr.sun_path, path);

    if (connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
        close(fd);
        return {};
    }

    std::string msg = cmd;
    if (msg.empty() || msg.back() != '\n')
        msg.push_back('\n');
    (void)write(fd, msg.data(), msg.size());

    char buf[256];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0)
        return {};
    buf[n] = '\0';
    return std::string(buf);
}

bool ensureDaemonRunning()
{
    if (sendDaemonCommand("PING").rfind("PONG", 0) == 0)
        return true;

    std::string bin = findDaemonBinary();
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        execl(bin.c_str(), bin.c_str(), nullptr);
        execlp(kDaemonName, kDaemonName, nullptr);
        _exit(127);
    }
    if (pid < 0)
        return false;

    for (int i = 0; i < 30; ++i) {
        usleep(25000);
        if (sendDaemonCommand("PING").rfind("PONG", 0) == 0)
            return true;
    }
    return false;
}

std::string formatConfigCommand(const char* verb, const CfCornersConfig& cfg)
{
    char buf[128];
    snprintf(buf, sizeof(buf), "%s enabled=%d radius=%.2f continuous=%d",
             verb, cfg.enabled ? 1 : 0, cfg.radius, cfg.continuous ? 1 : 0);
    return buf;
}

std::string formatRadiusText(double radius)
{
    char buf[32];
    snprintf(buf, sizeof(buf), "%d px", static_cast<int>(std::lround(radius)));
    return buf;
}

// Live preview card rendering a miniature display bezel with Cutefish's
// exact cubic superellipse (or circular) corner geometry.
class CornerPreviewView : public View
{
public:
    void setState(bool enabled, double radius, bool continuous)
    {
        m_enabled = enabled;
        m_radius = radius;
        m_continuous = continuous;
        requestPaint();
    }

    SizeF sizeHint() const override { return {0, 126}; }

protected:
    void paint(Painter& painter) override
    {
        const Theme& theme = Theme::current();
        const RectF bounds = localRect();
        if (bounds.width <= 0 || bounds.height <= 0)
            return;

        // Subtle outer screen bezel frame
        const Color bezelColor = theme.darkMode ? Color::rgb(0x0B0B0D) : Color::rgb(0x1C1C1E);
        painter.drawRoundedRect(bounds, {12, 0, Corners::Continuous}, bezelColor, 1,
                                theme.darkMode ? Color::fromArgb(0x28FFFFFF)
                                               : Color::fromArgb(0x22000000));

        const RectF screen = bounds.adjusted(6, 6, -6, -6);
        const double r = m_enabled ? m_radius : 0.0;
        const Corners shape = m_continuous ? Corners::Continuous : Corners::Circular;

        // Wallpaper-inspired subtle gradient inside the preview display
        LinearGradient wp = LinearGradient::vertical(
            screen,
            theme.darkMode ? Color::rgb(0x1F3568) : Color::rgb(0x4E92FF),
            theme.darkMode ? Color::rgb(0x3B235A) : Color::rgb(0x8E7DFF));

        painter.save();
        if (r > 0.0)
            painter.clipRoundedRect(screen, r, shape);
        painter.fillRoundedRect(screen, r, wp, shape);

        // Miniature top menu bar strip
        painter.fillRect({screen.x, screen.y, screen.width, 16},
                         theme.darkMode ? Color::fromArgb(0x66000000)
                                        : Color::fromArgb(0x55FFFFFF));

        // Miniature dock pill at bottom center
        const double dockW = std::min(120.0, screen.width * 0.42);
        const RectF dock{screen.x + (screen.width - dockW) * 0.5,
                         screen.bottom() - 22, dockW, 16};
        painter.drawRoundedRect(dock, {6, 0, Corners::Continuous},
                                theme.darkMode ? Color::fromArgb(0x66222226)
                                               : Color::fromArgb(0x88FFFFFF),
                                0.5, Color::fromArgb(0x40FFFFFF));

        // Subtle miniature app window centered inside the preview screen
        const double winW = std::min(180.0, screen.width * 0.52);
        const double winH = 52.0;
        const RectF miniWin{screen.x + (screen.width - winW) * 0.5,
                            screen.y + 24, winW, winH};
        painter.drawRoundedRect(miniWin, {std::min(10.0, theme.windowRadius), 0, Corners::Continuous},
                                theme.darkMode ? Color::fromArgb(0xE8262629)
                                               : Color::fromArgb(0xECFFFFFF),
                                0.5,
                                theme.darkMode ? Color::fromArgb(0x30FFFFFF)
                                               : Color::fromArgb(0x18000000));

        // Miniature traffic lights on the app window
        const double cy = miniWin.y + 10;
        painter.fillEllipse({miniWin.x + 10, cy - 3, 6, 6}, accent::red);
        painter.fillEllipse({miniWin.x + 20, cy - 3, 6, 6}, accent::orange);
        painter.fillEllipse({miniWin.x + 30, cy - 3, 6, 6}, accent::green);

        painter.restore();

        // Thin inner rim highlighting the active display corner curve
        if (r > 0.0) {
            painter.strokeRoundedRect(screen, r, Color::fromArgb(0x48FFFFFF), 1, shape);
        }
    }

private:
    bool m_enabled = true;
    double m_radius = CF_CORNERS_DEFAULT_RADIUS;
    bool m_continuous = true;
};

// Native Cutefish grouped settings card container
class CardView : public Column
{
public:
    CardView()
    {
        setMargins(Margins::all(14));
        setSpacing(10);
    }

protected:
    void paint(Painter& painter) override
    {
        const Theme& theme = Theme::current();
        const Color bg = theme.darkMode ? theme.secondBackground.lighter(1.12)
                                        : Color::rgb(0xFFFFFF);
        const Color border = theme.darkMode ? Color::fromArgb(0x1CFFFFFF)
                                            : Color::fromArgb(0x14000000);
        painter.drawRoundedRect(localRect(), {theme.bigRadius, 0, Corners::Continuous},
                                bg, 1, border);
    }
};

class SeparatorView : public View
{
public:
    SizeF sizeHint() const override { return {0, 1}; }

protected:
    void paint(Painter& painter) override
    {
        const Theme& theme = Theme::current();
        const Color line = theme.darkMode ? Color::fromArgb(0x18FFFFFF)
                                          : Color::fromArgb(0x12000000);
        painter.drawHorizontalLine(0, 0, localRect().width, line, 1);
    }
};

View* makeSettingRow(Column* card, const std::string& title, const std::string& subtitle,
                     std::unique_ptr<View> control, Label** outSubtitle = nullptr)
{
    auto* row = card->addChild<Row>();
    LayoutHints rowHints;
    rowHints.fillWidth = true;
    row->setLayoutHints(rowHints);
    row->setSpacing(12);

    auto* textCol = row->addChild<Column>();
    LayoutHints textHints;
    textHints.fillWidth = true;
    textHints.stretch = 1;
    textHints.alignment = Alignment::Center;
    textCol->setLayoutHints(textHints);
    textCol->setSpacing(2);

    auto* titleLbl = textCol->addChild<Label>(title);
    titleLbl->setWeight(500);
    LayoutHints titleHints;
    titleHints.fillWidth = true;
    titleLbl->setLayoutHints(titleHints);

    if (!subtitle.empty()) {
        auto* subLbl = textCol->addChild<Label>(subtitle);
        subLbl->setFontSize(Theme::current().smallFontSize());
        subLbl->setColor(ColorId::DisabledText);
        LayoutHints subHints;
        subHints.fillWidth = true;
        subLbl->setLayoutHints(subHints);
        if (outSubtitle)
            *outSubtitle = subLbl;
    }

    LayoutHints ctrlHints;
    ctrlHints.alignment = Alignment::Center;
    control->setLayoutHints(ctrlHints);
    View* ptr = control.get();
    row->addChild(std::move(control));
    return ptr;
}

} // namespace

int main(int argc, char** argv)
{
    Application app(argc, argv);
    app.setApplicationId("cutefish-corners");

    CfCornersConfig cfg;
    cf_config_load(&cfg);
    ensureDaemonRunning();

    // Sync initial state from running daemon if present
    std::string state = sendDaemonCommand("GET");
    if (state.rfind("OK ", 0) == 0) {
        int en = cfg.enabled ? 1 : 0;
        int cont = cfg.continuous ? 1 : 0;
        double rad = cfg.radius;
        if (sscanf(state.c_str(), "OK enabled=%d radius=%lf continuous=%d", &en, &rad, &cont) == 3) {
            cfg.enabled = (en != 0);
            cfg.radius = rad;
            cfg.continuous = (cont != 0);
            cf_config_clamp(&cfg);
        }
    }

    Window window;
    window.setTitle("Display Corners");
    window.setUserResizable(false);
    window.setMinimumSize({420, 502});
    window.setMaximumSize({420, 502});
    window.resize({420, 502});
    window.setFitsContentHeight(true);

    auto root = std::make_unique<Column>();
    root->setSpacing(0);

    // Native Cutefish window header
    auto* header = root->addChild<WindowHeader>(42);
    LayoutHints headerHints;
    headerHints.fillWidth = true;
    header->setLayoutHints(headerHints);
    header->setMaximizeVisible(false);
    header->setMaximizeEnabled(false);

    auto* headerTitle = header->setContent<Label>("Display Corners");
    headerTitle->setWeight(600);
    headerTitle->setTextAlignment(Label::TextAlignment::Center);
    headerTitle->setVerticallyCentered(true);
    LayoutHints htHints;
    htHints.fillWidth = true;
    htHints.fillHeight = true;
    headerTitle->setLayoutHints(htHints);

    // Main content column
    auto* content = root->addChild<Column>();
    LayoutHints contentHints;
    contentHints.fillWidth = true;
    contentHints.fillHeight = true;
    content->setLayoutHints(contentHints);
    content->setMargins({16, 4, 16, 16});
    content->setSpacing(12);

    // Live corner preview
    auto* preview = content->addChild<CornerPreviewView>();
    LayoutHints previewHints;
    previewHints.fillWidth = true;
    previewHints.preferredHeight = 126;
    preview->setLayoutHints(previewHints);
    preview->setState(cfg.enabled, cfg.radius, cfg.continuous);

    // Settings card
    auto* card = content->addChild<CardView>();
    LayoutHints cardHints;
    cardHints.fillWidth = true;
    card->setLayoutHints(cardHints);

    auto enableSwitchPtr = std::make_unique<Switch>();
    enableSwitchPtr->setChecked(cfg.enabled);
    auto* enableSwitch = static_cast<Switch*>(
        makeSettingRow(card, "Rounded Corners", "Round all four corners of every display",
                       std::move(enableSwitchPtr)));

    auto* sep1 = card->addChild<SeparatorView>();
    LayoutHints sepHints;
    sepHints.fillWidth = true;
    sep1->setLayoutHints(sepHints);

    // Corner radius row with live readout
    auto* radiusHeader = card->addChild<Row>();
    LayoutHints rhHints;
    rhHints.fillWidth = true;
    radiusHeader->setLayoutHints(rhHints);

    auto* radiusTitle = radiusHeader->addChild<Label>("Corner Radius");
    radiusTitle->setWeight(500);
    LayoutHints rtHints;
    rtHints.fillWidth = true;
    rtHints.stretch = 1;
    radiusTitle->setLayoutHints(rtHints);

    auto* radiusValue = radiusHeader->addChild<Label>(formatRadiusText(cfg.radius));
    radiusValue->setWeight(600);
    radiusValue->setFontFeatures({{"tnum", 1}});
    radiusValue->setColor(ColorId::Highlight);
    radiusValue->setTextAlignment(Label::TextAlignment::Right);

    auto* slider = card->addChild<Slider>();
    LayoutHints sliderHints;
    sliderHints.fillWidth = true;
    slider->setLayoutHints(sliderHints);
    slider->setRange(CF_CORNERS_MIN_RADIUS, CF_CORNERS_MAX_RADIUS);
    slider->setStepSize(1.0);
    slider->setSnapMode(Slider::SnapMode::SnapAlways);
    slider->setValue(cfg.radius);
    slider->setEnabled(cfg.enabled);
    slider->setValueToolTip([](double v) { return formatRadiusText(v); });

    // Preset chips row
    auto* presets = card->addChild<Row>();
    LayoutHints pHints;
    pHints.fillWidth = true;
    presets->setLayoutHints(pHints);
    presets->setSpacing(6);

    struct Preset {
        const char* label;
        double value;
    };
    const Preset kPresets[] = {
        {"0", 0.0},
        {"10", 10.0},
        {"14 Native", CF_CORNERS_DEFAULT_RADIUS},
        {"22", 22.0},
        {"30", 30.0},
    };

    auto applyLive = [&](bool persist) {
        preview->setState(cfg.enabled, cfg.radius, cfg.continuous);
        radiusValue->setText(formatRadiusText(cfg.radius));
        slider->setEnabled(cfg.enabled);
        const char* verb = persist ? "APPLY" : "SET";
        if (cfg.enabled)
            ensureDaemonRunning();
        std::string resp = sendDaemonCommand(formatConfigCommand(verb, cfg));
        if (resp.empty() && persist)
            cf_config_save(&cfg);
        else if (persist)
            cf_config_save(&cfg);
    };

    for (const Preset& preset : kPresets) {
        auto* btn = presets->addChild<Button>(preset.label);
        LayoutHints bHints;
        bHints.fillWidth = true;
        bHints.stretch = (preset.value == CF_CORNERS_DEFAULT_RADIUS) ? 1.7 : 1.0;
        bHints.preferredHeight = 28;
        btn->setLayoutHints(bHints);
        btn->onClicked = [&, val = preset.value] {
            cfg.enabled = true;
            cfg.radius = val;
            enableSwitch->setChecked(true);
            slider->setValue(val);
            applyLive(true);
        };
    }

    auto* sep2 = card->addChild<SeparatorView>();
    sep2->setLayoutHints(sepHints);

    auto squircleSwitchPtr = std::make_unique<Switch>();
    squircleSwitchPtr->setChecked(cfg.continuous);
    auto* squircleSwitch = static_cast<Switch*>(
        makeSettingRow(card, "Squircle Corners", "Continuous curve matching Cutefish windows",
                       std::move(squircleSwitchPtr)));

    auto* sep3 = card->addChild<SeparatorView>();
    sep3->setLayoutHints(sepHints);

    const std::string initialPatchStatus = queryPatchStatus();
    const bool initialPatchEnabled = (initialPatchStatus != "disabled");
    Label* patchSubtitle = nullptr;
    auto patchSwitchPtr = std::make_unique<Switch>();
    patchSwitchPtr->setChecked(initialPatchEnabled);
    auto* patchSwitch = static_cast<Switch*>(
        makeSettingRow(card, "Super+Tab Overview Patch", patchStatusSubtitle(initialPatchStatus),
                       std::move(patchSwitchPtr), &patchSubtitle));

    auto* sep4 = card->addChild<SeparatorView>();
    sep4->setLayoutHints(sepHints);

    auto autostartSwitchPtr = std::make_unique<Switch>();
    autostartSwitchPtr->setChecked(isAutostartEnabled());
    auto* autostartSwitch = static_cast<Switch*>(
        makeSettingRow(card, "Start at Login", "Launch lightweight corner daemon automatically",
                       std::move(autostartSwitchPtr)));

    // Subtle footer hint
    auto* footer = content->addChild<Label>(
        "Closing this window leaves only the tiny corner daemon running in memory.");
    footer->setFontSize(Theme::current().smallFontSize());
    footer->setColor(ColorId::DisabledText);
    footer->setTextAlignment(Label::TextAlignment::Center);
    LayoutHints footHints;
    footHints.fillWidth = true;
    footer->setLayoutHints(footHints);

    // Wire up interactive controls
    enableSwitch->onToggled = [&](bool checked) {
        cfg.enabled = checked;
        applyLive(true);
    };

    slider->onMoved = [&](double value) {
        cfg.radius = std::round(value);
        applyLive(false);
    };

    slider->onPressedChanged = [&] {
        if (!slider->isPressed())
            applyLive(true);
    };

    squircleSwitch->onToggled = [&](bool checked) {
        cfg.continuous = checked;
        applyLive(true);
    };

    patchSwitch->onToggled = [&](bool checked) {
        std::string helper = findPatchHelper();
        std::vector<std::string> cmd = {"pkexec", helper, checked ? "enable" : "disable"};
        if (checked) {
            std::string lib = findPatchLib();
            if (!lib.empty())
                cmd.push_back(lib);
        }
        int rc = 0;
        std::string out = runCommandOutput(cmd, &rc);
        std::string st = queryPatchStatus();
        bool actualEnabled = (st != "disabled");
        patchSwitch->setChecked(actualEnabled);
        if (patchSubtitle) {
            if (rc != 0 && !out.empty() && out.find("dismissed") == std::string::npos &&
                out.find("Cancelled") == std::string::npos) {
                patchSubtitle->setText("Patch failed: " + out.substr(0, 48));
            } else if (actualEnabled && st == "pending") {
                patchSubtitle->setText("Enabled — sign out and back in to apply");
            } else if (!actualEnabled && initialPatchStatus == "active") {
                patchSubtitle->setText("Removed — sign out and back in to finish");
            } else {
                patchSubtitle->setText(patchStatusSubtitle(st));
            }
        }
    };

    autostartSwitch->onToggled = [&](bool checked) {
        setAutostartEnabled(checked);
    };

    window.onCloseRequested = [&] {
        cf_config_save(&cfg);
        sendDaemonCommand("SAVE");
        app.quit(0);
    };

    window.setContentView(std::move(root));
    window.show();
    return app.run();
}
