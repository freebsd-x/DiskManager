// DiskManager.xapp — Disk & Partition Manager for FreeBSD-X
//
// Layout (880×560):
//   Title bar  │ main row: left panel (250px) | right panel (flex)
//   Left  : Disks list (scrollable) + ZFS Pools section
//   Right : Partitions for the selected disk (scrollable)
//   Footer: status label + Mount / Unmount / Format / Eject buttons
//           (Format mode shows inline fs-type / label inputs)

#include "xkit/widget.h"
#include "xkit/translator.h"
#include "xkit/application.h"
#include "xkit/xbus_client.h"
#include "shared/protocol.h"
#include <memory>
#include <string>
#include <string_view>
#include <vector>
#include <mutex>
#include <thread>
#include <chrono>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include "shared/icons.h"

using namespace fbx::xkit;
using namespace fbx::shared;

// ── Format helpers ────────────────────────────────────────────────────────────

static std::string fmtBytes(uint64_t b) {
    if (b == 0) return "0 B";
    const char* units[] = { "B", "KB", "MB", "GB", "TB" };
    int u = 0;
    double v = static_cast<double>(b);
    while (v >= 1024.0 && u < 4) { v /= 1024.0; ++u; }
    char buf[32];
    if (u == 0) std::snprintf(buf, sizeof(buf), "%.0f %s", v, units[u]);
    else        std::snprintf(buf, sizeof(buf), "%.1f %s", v, units[u]);
    return buf;
}


// ── App ───────────────────────────────────────────────────────────────────────

int main(int argc, char** argv) {
    (void)argc; (void)argv;

    // ── Shared state ──────────────────────────────────────────────────────────
    auto selected_disk      = std::make_shared<std::string>("");
    auto selected_partition = std::make_shared<std::string>("");  // full device name e.g. "ada0p1"
    auto selected_mounted   = std::make_shared<bool>(false);
    auto selected_removable = std::make_shared<bool>(false);
    auto status_str         = std::make_shared<std::string>("");
    auto format_fs          = std::make_shared<std::string>("ufs");  // "ufs", "fat32" or "xtfs"

    // Widget pointers populated inside Run
    auto disk_col_ptr     = std::make_shared<std::shared_ptr<FlexColumn>>();
    auto part_col_ptr     = std::make_shared<std::shared_ptr<FlexColumn>>();
    auto pool_col_ptr     = std::make_shared<std::shared_ptr<FlexColumn>>();
    auto section_hdr_ptr  = std::make_shared<std::shared_ptr<TextWidget>>();
    auto status_lbl_ptr   = std::make_shared<std::shared_ptr<TextWidget>>();
    auto footer_row_ptr   = std::make_shared<std::shared_ptr<FlexRow>>();
    auto label_input_ptr  = std::make_shared<std::shared_ptr<TextInputWidget>>();
    auto fs_btns          = std::make_shared<std::vector<std::pair<std::string, std::shared_ptr<ButtonWidget>>>>();

    // Deferred lambdas
    auto refresh_all         = std::make_shared<std::function<void()>>();
    auto refresh_partitions  = std::make_shared<std::function<void()>>();
    auto show_normal_footer  = std::make_shared<std::function<void()>>();
    auto show_format_footer  = std::make_shared<std::function<void()>>();

    static XBusClient* g_xbus = nullptr;

    auto set_status = [status_lbl_ptr, status_str](const std::string& msg) {
        *status_str = msg;
        if (*status_lbl_ptr) (*status_lbl_ptr)->setText(fbx::xkit::tr(msg));
    };

    // ── Build root ────────────────────────────────────────────────────────────
    auto root_col = std::make_shared<FlexColumn>(std::vector<std::shared_ptr<Widget>>{});
    root_col->setBackgroundColor(ThemeRole::Background);

    return XApplication::Run(root_col, "/tmp/freebsdx.sock", /*sandboxed=*/false,
                             /*is_shell=*/false,
        [&](XBusClient& xbus) {
            g_xbus = &xbus;
            XApplication::setTitle(fbx::xkit::tr("Disk Manager"));

            // ── Title row ────────────────────────────────────────────────────
            auto title_lbl = std::make_shared<TextWidget>(fbx::xkit::tr("Disk Manager"), textSize(TextRole::Subtitle));
            title_lbl->setColor(ThemeRole::Text);
            title_lbl->setFlexGrow(1.0f);

            auto refresh_btn = std::make_shared<ButtonWidget>(ICON_REFRESH " " + fbx::xkit::tr("Refresh"),
                [refresh_all, set_status]() {
                    if (*refresh_all) (*refresh_all)();
                    set_status(fbx::xkit::tr("Refreshed."));
                });
            refresh_btn->setFontSize(textSize(TextRole::Body));
            refresh_btn->setFixedSize(80.0f, 28.0f);
            refresh_btn->setBackgroundColor(ThemeRole::SurfaceRaised);

            auto title_row = std::make_shared<FlexRow>(
                std::vector<std::shared_ptr<Widget>>{ title_lbl, refresh_btn });
            title_row->setCrossAxisAlignment(CrossAxisAlignment::Center);
            title_row->setFixedSize(0.0f, 44.0f);
            title_row->setPadding(10.0f);
            title_row->setGap(8.0f);
            title_row->setBackgroundColor(ThemeRole::Surface);

            // ── Left panel ───────────────────────────────────────────────────
            auto disks_hdr = std::make_shared<TextWidget>(fbx::xkit::tr("DISKS"), textSize(TextRole::Caption));
            disks_hdr->setColor(ThemeRole::TextSecondary);
            disks_hdr->setPadding(6.0f);

            auto disks_hdr_row = std::make_shared<FlexRow>(
                std::vector<std::shared_ptr<Widget>>{ disks_hdr });
            disks_hdr_row->setFixedSize(0.0f, 28.0f);
            disks_hdr_row->setCrossAxisAlignment(CrossAxisAlignment::Center);
            disks_hdr_row->setBackgroundColor(ThemeRole::Surface);

            auto disk_col = std::make_shared<FlexColumn>(std::vector<std::shared_ptr<Widget>>{});
            disk_col->setGap(1.0f);
            *disk_col_ptr = disk_col;

            disk_col->setCrossAxisAlignment(CrossAxisAlignment::Stretch);
            auto disk_scroll = std::make_shared<ScrollViewWidget>(disk_col);
            disk_scroll->setFlexGrow(1.0f);

            // ZFS pools section
            auto pools_hdr = std::make_shared<TextWidget>(fbx::xkit::tr("ZFS POOLS"), textSize(TextRole::Caption));
            pools_hdr->setColor(ThemeRole::TextSecondary);
            pools_hdr->setPadding(6.0f);

            auto pools_hdr_row = std::make_shared<FlexRow>(
                std::vector<std::shared_ptr<Widget>>{ pools_hdr });
            pools_hdr_row->setFixedSize(0.0f, 28.0f);
            pools_hdr_row->setCrossAxisAlignment(CrossAxisAlignment::Center);
            pools_hdr_row->setBackgroundColor(ThemeRole::Surface);

            auto pool_col = std::make_shared<FlexColumn>(std::vector<std::shared_ptr<Widget>>{});
            pool_col->setGap(1.0f);
            *pool_col_ptr = pool_col;

            pool_col->setCrossAxisAlignment(CrossAxisAlignment::Stretch);
            auto pool_scroll = std::make_shared<ScrollViewWidget>(pool_col);
            pool_scroll->setFixedSize(0.0f, 130.0f);

            auto left_panel = std::make_shared<FlexColumn>(
                std::vector<std::shared_ptr<Widget>>{
                    disks_hdr_row, disk_scroll,
                    std::make_shared<DividerWidget>(0.5f),
                    pools_hdr_row, pool_scroll });
            left_panel->setFixedSize(250.0f, 0.0f);
            left_panel->setCrossAxisAlignment(CrossAxisAlignment::Stretch);
            left_panel->setBackgroundColor(ThemeRole::Surface);

            // ── Right panel ──────────────────────────────────────────────────
            auto section_hdr = std::make_shared<TextWidget>(fbx::xkit::tr("Select a disk"), textSize(TextRole::Body));
            section_hdr->setColor(ThemeRole::TextSecondary);
            section_hdr->setPadding(8.0f);
            section_hdr->setFlexGrow(1.0f);
            *section_hdr_ptr = section_hdr;

            auto section_hdr_row = std::make_shared<FlexRow>(
                std::vector<std::shared_ptr<Widget>>{ section_hdr });
            section_hdr_row->setFixedSize(0.0f, 36.0f);
            section_hdr_row->setCrossAxisAlignment(CrossAxisAlignment::Center);
            section_hdr_row->setBackgroundColor(ThemeRole::Surface);

            // Partitions render through a TableWidget (its own header); the
            // partition list column just hosts that table.
            auto part_col = std::make_shared<FlexColumn>(std::vector<std::shared_ptr<Widget>>{});
            part_col->setGap(1.0f);
            *part_col_ptr = part_col;

            auto part_scroll = std::make_shared<ScrollViewWidget>(part_col);
            part_scroll->setFlexGrow(1.0f);

            auto right_panel = std::make_shared<FlexColumn>(
                std::vector<std::shared_ptr<Widget>>{
                    section_hdr_row, part_scroll });
            right_panel->setFlexGrow(1.0f);
            right_panel->setCrossAxisAlignment(CrossAxisAlignment::Stretch);
            right_panel->setBackgroundColor(ThemeRole::Background);

            // ── Main content row ─────────────────────────────────────────────
            auto main_row = std::make_shared<FlexRow>(
                std::vector<std::shared_ptr<Widget>>{
                    left_panel,
                    std::make_shared<DividerWidget>(1.0f),
                    right_panel });
            main_row->setFlexGrow(1.0f);

            // ── Footer: normal mode ──────────────────────────────────────────
            auto status_lbl = std::make_shared<TextWidget>(fbx::xkit::tr("Ready"), textSize(TextRole::Body));
            status_lbl->setColor(ThemeRole::TextSecondary);
            status_lbl->setFlexGrow(1.0f);
            *status_lbl_ptr = status_lbl;

            // It's mounted in /media under its own name: the desktop picks the place.
            auto mount_btn = std::make_shared<ButtonWidget>(fbx::xkit::tr("Mount"),
                [selected_partition, selected_mounted, set_status, refresh_partitions]() {
                    if (selected_partition->empty()) { set_status(fbx::xkit::tr("Select a partition to mount.")); return; }
                    if (*selected_mounted) { set_status(fbx::xkit::tr("It is mounted already.")); return; }
                    if (!g_xbus) return;
                    set_status(fbx::xkit::tr("Mounting…"));
                    DiskMountRequest req{};
                    std::strncpy(req.device_, selected_partition->c_str(), sizeof(req.device_) - 1);
                    g_xbus->Call("com.freebsdx.Disk",
                        static_cast<uint32_t>(DiskOpcode::Mount),
                        {reinterpret_cast<const uint8_t*>(&req), sizeof(req)},
                        [set_status, refresh_partitions](const XBusMessage& r) {
                            DiskStatusResponse resp{};
                            std::memcpy(&resp, r.payload_, sizeof(resp));
                            resp.message_[sizeof(resp.message_)-1] = '\0';
                            set_status(resp.message_);
                            if (*refresh_partitions) (*refresh_partitions)();
                        });
                });
            mount_btn->setFontSize(textSize(TextRole::Body));
            mount_btn->setFixedSize(72.0f, 28.0f);
            mount_btn->setBackgroundColor(ThemeRole::AccentFill);

            auto unmount_btn = std::make_shared<ButtonWidget>(fbx::xkit::tr("Unmount"),
                [selected_partition, selected_mounted, set_status, show_normal_footer,
                 refresh_partitions]() {
                    if (selected_partition->empty()) {
                        set_status(fbx::xkit::tr("Select a partition to unmount."));
                        return;
                    }
                    if (!*selected_mounted) {
                        set_status(fbx::xkit::tr("Partition is not mounted."));
                        return;
                    }
                    if (!g_xbus) return;
                    DiskNameRequest req{};
                    std::strncpy(req.name_, selected_partition->c_str(), sizeof(req.name_) - 1);
                    g_xbus->Call("com.freebsdx.Disk",
                        static_cast<uint32_t>(DiskOpcode::Unmount),
                        {reinterpret_cast<const uint8_t*>(&req), sizeof(req)},
                        [set_status, refresh_partitions](const XBusMessage& r) {
                            DiskStatusResponse resp{};
                            std::memcpy(&resp, r.payload_, sizeof(resp));
                            resp.message_[sizeof(resp.message_)-1] = '\0';
                            set_status(resp.success_ ? "Unmounted." : fbx::xkit::trf("Error: {0}", {resp.message_}));
                            if (*refresh_partitions) (*refresh_partitions)();
                        });
                });
            unmount_btn->setFontSize(textSize(TextRole::Body));
            unmount_btn->setFixedSize(80.0f, 28.0f);
            unmount_btn->setBackgroundColor(ThemeRole::SurfaceRaised);

            auto format_lbl = std::make_shared<TextWidget>(fbx::xkit::tr("Format:"), textSize(TextRole::Body));
            format_lbl->setColor(ThemeRole::Danger);
            auto format_btn = std::make_shared<ButtonWidget>(fbx::xkit::tr("Format…"),
                [show_format_footer, selected_partition, selected_mounted, set_status, format_lbl]() {
                    if (selected_partition->empty()) { set_status(fbx::xkit::tr("Select a partition to format.")); return; }
                    if (*selected_mounted) { set_status(fbx::xkit::tr("Unmount it first.")); return; }
                    format_lbl->setText(fbx::xkit::trf("Erase everything on {0}?", {*selected_partition}));
                    if (*show_format_footer) (*show_format_footer)();
                });
            format_btn->setFontSize(textSize(TextRole::Body));
            format_btn->setFixedSize(80.0f, 28.0f);
            format_btn->setBackgroundColor(ThemeRole::DangerFill);

            auto eject_btn = std::make_shared<ButtonWidget>(fbx::xkit::tr("Eject"),
                [selected_disk, selected_removable, set_status, show_normal_footer,
                 refresh_all]() {
                    if (selected_disk->empty()) {
                        set_status(fbx::xkit::tr("Select a disk to eject."));
                        return;
                    }
                    if (!*selected_removable) {
                        set_status(fbx::xkit::tr("Only removable disks can be ejected."));
                        return;
                    }
                    if (!g_xbus) return;
                    DiskNameRequest req{};
                    std::strncpy(req.name_, selected_disk->c_str(), sizeof(req.name_) - 1);
                    g_xbus->Call("com.freebsdx.Disk",
                        static_cast<uint32_t>(DiskOpcode::Eject),
                        {reinterpret_cast<const uint8_t*>(&req), sizeof(req)},
                        [set_status, refresh_all](const XBusMessage& r) {
                            DiskStatusResponse resp{};
                            std::memcpy(&resp, r.payload_, sizeof(resp));
                            resp.message_[sizeof(resp.message_)-1] = '\0';
                            set_status(resp.success_ ? "Ejected." : fbx::xkit::trf("Error: {0}", {resp.message_}));
                            if (*refresh_all) (*refresh_all)();
                        });
                });
            eject_btn->setFontSize(textSize(TextRole::Body));
            eject_btn->setFixedSize(72.0f, 28.0f);
            eject_btn->setBackgroundColor(ThemeRole::SurfaceRaised);

            auto footer_row = std::make_shared<FlexRow>(
                std::vector<std::shared_ptr<Widget>>{
                    status_lbl, mount_btn, unmount_btn, format_btn, eject_btn });
            footer_row->setCrossAxisAlignment(CrossAxisAlignment::Center);
            footer_row->setFixedSize(0.0f, 44.0f);
            footer_row->setPadding(8.0f);
            footer_row->setGap(8.0f);
            footer_row->setBackgroundColor(ThemeRole::Surface);
            *footer_row_ptr = footer_row;

            // ── Mount footer ─────────────────────────────────────────────────
            auto label_input = std::make_shared<TextInputWidget>("");
            label_input->setPlaceholder(fbx::xkit::tr("Label (optional)"));
            label_input->setFlexGrow(1.0f);
            label_input->setFixedSize(0.0f, 28.0f);
            label_input->setPadding(8.0f);
            label_input->setBorderRadius(radius::control);
            label_input->setBackgroundColor(ThemeRole::Background);   // a field, set into the footer
            *label_input_ptr = label_input;

            // The kinds there are, one of them chosen.
            const auto fs_btn = [format_fs, fs_btns](const std::string& fs, const std::string& name, float width) {
                auto b = std::make_shared<ButtonWidget>(name, [format_fs, fs_btns, fs]() {
                    *format_fs = fs;
                    for (const auto& [kind, other] : *fs_btns)
                        other->setBackgroundColor(kind == fs ? ThemeRole::AccentFill : ThemeRole::SurfaceRaised);
                });
                b->setFontSize(textSize(TextRole::Body));
                b->setFixedSize(width, 28.0f);
                b->setBackgroundColor(*format_fs == fs ? ThemeRole::AccentFill : ThemeRole::SurfaceRaised);
                fs_btns->emplace_back(fs, b);
                return b;
            };
            auto fs_ufs_btn = fs_btn("ufs", fbx::xkit::tr("UFS"), 50.0f);
            auto fs_fat_btn = fs_btn("fat32", fbx::xkit::tr("FAT32"), 58.0f);
            auto fs_xtfs_btn = fs_btn("xtfs", fbx::xkit::tr("XTFS"), 58.0f);

            auto format_confirm_btn = std::make_shared<ButtonWidget>(fbx::xkit::tr("Erase"),
                [selected_partition, format_fs, label_input_ptr, set_status,
                 show_normal_footer, refresh_partitions]() {
                    if (selected_partition->empty()) {
                        set_status(fbx::xkit::tr("Select a partition to format."));
                        if (*show_normal_footer) (*show_normal_footer)();
                        return;
                    }
                    if (!g_xbus) return;
                    std::string lbl = (*label_input_ptr) ? (*label_input_ptr)->getText() : "";
                    DiskFormatRequest req{};
                    std::strncpy(req.device_,  selected_partition->c_str(), sizeof(req.device_)  - 1);
                    std::strncpy(req.fs_type_, format_fs->c_str(),          sizeof(req.fs_type_) - 1);
                    std::strncpy(req.label_,   lbl.c_str(),                 sizeof(req.label_)   - 1);
                    g_xbus->Call("com.freebsdx.Disk",
                        static_cast<uint32_t>(DiskOpcode::Format),
                        {reinterpret_cast<const uint8_t*>(&req), sizeof(req)},
                        [set_status, refresh_partitions](const XBusMessage& r) {
                            DiskStatusResponse resp{};
                            std::memcpy(&resp, r.payload_, sizeof(resp));
                            resp.message_[sizeof(resp.message_)-1] = '\0';
                            set_status(resp.success_ ? "Format complete." : fbx::xkit::trf("Error: {0}", {resp.message_}));
                            if (*refresh_partitions) (*refresh_partitions)();
                        });
                    if (*show_normal_footer) (*show_normal_footer)();
                });
            format_confirm_btn->setFontSize(textSize(TextRole::Body));
            format_confirm_btn->setFixedSize(72.0f, 28.0f);
            format_confirm_btn->setBackgroundColor(ThemeRole::DangerFill);

            auto format_cancel_btn = std::make_shared<ButtonWidget>(fbx::xkit::tr("Cancel"),
                [show_normal_footer]() {
                    if (*show_normal_footer) (*show_normal_footer)();
                });
            format_cancel_btn->setFontSize(textSize(TextRole::Body));
            format_cancel_btn->setFixedSize(72.0f, 28.0f);
            format_cancel_btn->setBackgroundColor(ThemeRole::SurfaceRaised);


            // ── Footer mode switchers ─────────────────────────────────────────
            *show_normal_footer = [footer_row_ptr,
                                   status_lbl, mount_btn, unmount_btn,
                                   format_btn, eject_btn]() {
                auto fr = *footer_row_ptr;
                if (!fr) return;
                fr->clearChildren();
                fr->addChild(status_lbl);
                fr->addChild(mount_btn);
                fr->addChild(unmount_btn);
                fr->addChild(format_btn);
                fr->addChild(eject_btn);
            };

            *show_format_footer = [footer_row_ptr,
                                   format_lbl, fs_ufs_btn, fs_fat_btn, fs_xtfs_btn,
                                   label_input, format_confirm_btn, format_cancel_btn]() {
                auto fr = *footer_row_ptr;
                if (!fr) return;
                fr->clearChildren();
                fr->addChild(format_lbl);
                fr->addChild(fs_ufs_btn);
                fr->addChild(fs_fat_btn);
                fr->addChild(fs_xtfs_btn);
                fr->addChild(label_input);
                fr->addChild(format_confirm_btn);
                fr->addChild(format_cancel_btn);
            };

            // ── Assemble root ────────────────────────────────────────────────
            root_col->addChild(title_row);
            root_col->addChild(std::make_shared<DividerWidget>(1.0f));
            root_col->addChild(main_row);
            root_col->addChild(std::make_shared<DividerWidget>(1.0f));
            root_col->addChild(footer_row);

            // ── refresh_partitions lambda ─────────────────────────────────────
            // (A later refresh takes over from one still being answered: `turn`.)
            auto part_turn = std::make_shared<uint32_t>(0), disk_turn = std::make_shared<uint32_t>(0),
                 pool_turn = std::make_shared<uint32_t>(0);
            *refresh_partitions = [selected_disk, selected_partition, selected_mounted,
                                   section_hdr_ptr, part_col_ptr, part_turn]() {
                if (selected_disk->empty()) return;
                if (!g_xbus) return;

                if (!*part_col_ptr) return;
                const uint32_t turn = ++*part_turn;

                // Request partition list (up to 32 pages of 1 each)
                auto disk_name = *selected_disk;
                auto parts = std::make_shared<std::vector<PartitionInfo>>();

                auto fetch_page = std::make_shared<std::function<void(uint32_t)>>();
                *fetch_page = [disk_name, part_col_ptr, selected_partition,
                               selected_mounted, parts, fetch_page, part_turn, turn](uint32_t page) {
                    DiskPartitionsRequest req{};
                    std::strncpy(req.disk_, disk_name.c_str(), sizeof(req.disk_) - 1);
                    req.page_ = page;
                    g_xbus->Call("com.freebsdx.Disk",
                        static_cast<uint32_t>(DiskOpcode::ListPartitions),
                        {reinterpret_cast<const uint8_t*>(&req), sizeof(req)},
                        [part_col_ptr, selected_partition, selected_mounted,
                         parts, fetch_page, page, part_turn, turn](const XBusMessage& r) {
                            if (turn != *part_turn) return;
                            if (r.opcode_ != static_cast<uint32_t>(DiskOpcode::ListPartitions)) return;
                            PartitionListPage pg{};
                            std::memcpy(&pg, r.payload_, sizeof(pg));
                            PartitionInfo& p = pg.partition_;
                            p.name_[sizeof(p.name_)-1]='\0';
                            p.fs_type_[sizeof(p.fs_type_)-1]='\0';
                            p.mount_point_[sizeof(p.mount_point_)-1]='\0';
                            p.label_[sizeof(p.label_)-1]='\0';
                            if (p.name_[0]) parts->push_back(p);   // (none at all: a page without one)
                            if (pg.has_more_) { if (*fetch_page) (*fetch_page)(page + 1); return; }

                            // Last page — render the whole partition set as one TableWidget.
                            auto col = *part_col_ptr;
                            if (!col) return;
                            col->clearChildren();

                            std::vector<TableColumn> columns{
                                {fbx::xkit::tr("Device"), 130.0f}, {"FS", 70.0f},
                                {fbx::xkit::tr("Size"), 84.0f, CellAlign::Right}, {fbx::xkit::tr("Used"), 60.0f, CellAlign::Right},
                                {fbx::xkit::tr("Mount point"), 170.0f, CellAlign::Left, 2.0f}, {fbx::xkit::tr("Label"), 110.0f, CellAlign::Left, 1.0f}};
                            std::vector<std::vector<std::string>> rows;
                            rows.reserve(parts->size());
                            for (const PartitionInfo& pi : *parts) {
                                char used_buf[16] = "?";
                                if (pi.size_bytes_ > 0 && pi.used_bytes_ <= pi.size_bytes_)
                                    std::snprintf(used_buf, sizeof(used_buf), "%llu%%",
                                        (unsigned long long)(100 * pi.used_bytes_ / pi.size_bytes_));
                                rows.push_back({
                                    pi.name_, pi.fs_type_, fmtBytes(pi.size_bytes_), used_buf,
                                    pi.is_mounted_ ? std::string(pi.mount_point_) : std::string("—"),
                                    pi.label_});
                            }

                            auto table = std::make_shared<TableWidget>(
                                std::move(columns), std::move(rows),
                                [parts, selected_partition, selected_mounted](int i) {
                                    if (i < 0 || i >= static_cast<int>(parts->size())) return;
                                    const PartitionInfo& pi = (*parts)[static_cast<size_t>(i)];
                                    *selected_partition = pi.name_;
                                    *selected_mounted   = pi.is_mounted_ != 0;
                                });
                            table->setSortable(false);
                            // The one selected stays so, with what it is now: mounted or not. One
                            // that's alone is meant without a click.
                            if (selected_partition->empty() && parts->size() == 1) *selected_partition = (*parts)[0].name_;
                            bool there = false;
                            for (size_t i = 0; i < parts->size() && !there; ++i)
                                if ((*parts)[i].name_ == *selected_partition) {
                                    there = true;
                                    *selected_mounted = (*parts)[i].is_mounted_ != 0;
                                    table->setSelectedRow(static_cast<int>(i));
                                }
                            if (!there) { *selected_partition = ""; *selected_mounted = false; }
                            col->addChild(table);
                        });
                };
                (*fetch_page)(0);

                // Update section header
                if (*section_hdr_ptr)
                    (*section_hdr_ptr)->setText(fbx::xkit::trf("Partitions — {0}", {disk_name}));
            };

            // ── refresh_all lambda ────────────────────────────────────────────
            *refresh_all = [disk_col_ptr, pool_col_ptr, part_col_ptr, section_hdr_ptr,
                            selected_disk, selected_partition, selected_mounted,
                            selected_removable, refresh_partitions, disk_turn, pool_turn, part_turn]() {
                if (!g_xbus) return;

                // ---- Disk list ----
                const uint32_t turn = ++*disk_turn;
                auto still = std::make_shared<bool>(false);   // the disk that's selected is there

                auto fetch_disk = std::make_shared<std::function<void(uint32_t)>>();
                *fetch_disk = [disk_col_ptr, part_col_ptr, section_hdr_ptr, selected_disk, selected_partition,
                               selected_mounted, selected_removable,
                               refresh_partitions, fetch_disk, disk_turn, part_turn, turn, still](uint32_t page) {
                    uint32_t pg_idx = page;
                    g_xbus->Call("com.freebsdx.Disk",
                        static_cast<uint32_t>(DiskOpcode::ListDisks),
                        {reinterpret_cast<const uint8_t*>(&pg_idx), sizeof(pg_idx)},
                        [disk_col_ptr, part_col_ptr, section_hdr_ptr, selected_disk, selected_partition,
                         selected_mounted, selected_removable,
                         refresh_partitions, fetch_disk, page, disk_turn, part_turn, turn, still](const XBusMessage& r) {
                            if (turn != *disk_turn) return;
                            DiskListPage pg{};
                            std::memcpy(&pg, r.payload_, sizeof(pg));

                            auto dc2 = *disk_col_ptr;
                            if (!dc2) return;
                            if (page == 0) dc2->clearChildren();

                            DiskInfo& d = pg.disk_;
                            d.name_[sizeof(d.name_)-1]  = '\0';
                            d.model_[sizeof(d.model_)-1] = '\0';

                            std::string dname = d.name_;
                            bool is_removable = d.is_removable_ != 0;
                            bool is_sel = (dname == *selected_disk);

                            char size_buf[24];
                            std::snprintf(size_buf, sizeof(size_buf), "%s",
                                fmtBytes(d.size_bytes_).c_str());

                            std::string model = d.model_;
                            if (model.size() > 22) model = model.substr(0, 22);

                            std::string line = dname + "  " + size_buf;
                            if (!model.empty()) line += "  " + model;

                            auto name_lbl = std::make_shared<TextWidget>(dname, textSize(TextRole::Body));
                            name_lbl->setColor(ThemeRole::Text);

                            auto info_lbl = std::make_shared<TextWidget>(
                                std::string(size_buf) + (is_removable ? "  " ICON_EJECT : ""), textSize(TextRole::Caption));
                            info_lbl->setColor(ThemeRole::TextSecondary);

                            auto model_lbl = std::make_shared<TextWidget>(model, textSize(TextRole::Caption));
                            model_lbl->setColor(ThemeRole::TextSecondary);

                            auto entry_col = std::make_shared<FlexColumn>(
                                std::vector<std::shared_ptr<Widget>>{ name_lbl, info_lbl, model_lbl,
                                    // as wide as the button, which would centre it otherwise
                                    std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{
                                        std::make_shared<Spacer>(1, 0, true)}) });
                            entry_col->setGap(2.0f);

                            auto entry_btn = std::make_shared<ButtonWidget>(
                                entry_col,
                                [dname, is_removable, selected_disk, selected_partition,
                                 selected_mounted, selected_removable,
                                 refresh_partitions, disk_col_ptr]() {
                                    *selected_disk      = dname;
                                    *selected_partition = "";
                                    *selected_mounted   = false;
                                    *selected_removable = is_removable;
                                    if (*refresh_partitions) (*refresh_partitions)();
                                    // Update selection highlight
                                    auto dc3 = *disk_col_ptr;
                                    if (!dc3) return;
                                    for (size_t i = 0; i < dc3->childCount(); ++i) {
                                        auto btn = std::dynamic_pointer_cast<ButtonWidget>(
                                            dc3->childAt(i));
                                        if (btn) {
                                            auto inner = std::dynamic_pointer_cast<FlexColumn>(
                                                btn->getContent());
                                            if (inner && inner->childCount() > 0) {
                                                auto top = std::dynamic_pointer_cast<TextWidget>(
                                                    inner->childAt(0));
                                                if (top) {
                                                    bool sel = (top->getText() == dname);
                                                    btn->setBackgroundColor(
                                                        sel ? ThemeRole::AccentSubtle
                                                            : ThemeRole::Surface);
                                                }
                                            }
                                        }
                                    }
                                });
                            entry_btn->setPadding(8.0f);
                            entry_btn->setFixedSize(0.0f, 56.0f);
                            entry_btn->setBackgroundColor(
                                is_sel ? ThemeRole::AccentSubtle
                                       : ThemeRole::Surface);
                            dc2->addChild(entry_btn);

                            *still = *still || is_sel;
                            if (pg.has_more_) {
                                if (*fetch_disk) (*fetch_disk)(page + 1);
                            } else if (!*still && !selected_disk->empty()) {   // pulled out, or switched off
                                ++*part_turn;
                                *selected_disk = *selected_partition = "";
                                *selected_mounted = *selected_removable = false;
                                if (*part_col_ptr) (*part_col_ptr)->clearChildren();
                                if (*section_hdr_ptr) (*section_hdr_ptr)->setText(fbx::xkit::tr("Select a disk"));
                            }
                        });
                };
                (*fetch_disk)(0);

                // ---- ZFS pool list ----
                const uint32_t pools = ++*pool_turn;
                auto fetch_pool = std::make_shared<std::function<void(uint32_t)>>();
                *fetch_pool = [pool_col_ptr, fetch_pool, pool_turn, pools](uint32_t page) {
                    uint32_t pg_idx = page;
                    g_xbus->Call("com.freebsdx.Disk",
                        static_cast<uint32_t>(DiskOpcode::ListZpools),
                        {reinterpret_cast<const uint8_t*>(&pg_idx), sizeof(pg_idx)},
                        [pool_col_ptr, fetch_pool, page, pool_turn, pools](const XBusMessage& r) {
                            if (pools != *pool_turn) return;
                            ZpoolListPage pg{};
                            std::memcpy(&pg, r.payload_, sizeof(pg));

                            auto pc2 = *pool_col_ptr;
                            if (!pc2) return;
                            if (page == 0) pc2->clearChildren();

                            ZpoolInfo& z = pg.pool_;
                            z.name_[sizeof(z.name_)-1]     = '\0';
                            z.health_[sizeof(z.health_)-1]  = '\0';

                            std::string zname  = z.name_;
                            std::string health = z.health_;
                            const ThemeRole hcol = health == "ONLINE" ? ThemeRole::Success : ThemeRole::Warning;

                            auto n_lbl = std::make_shared<TextWidget>(zname, textSize(TextRole::Body));
                            n_lbl->setColor(ThemeRole::Text);
                            n_lbl->setFlexGrow(1.0f);

                            auto h_lbl = std::make_shared<TextWidget>(health, textSize(TextRole::Caption));
                            h_lbl->setColor(hcol);

                            char sz_buf[24];
                            std::snprintf(sz_buf, sizeof(sz_buf), "%s",
                                fmtBytes(z.size_bytes_).c_str());
                            auto s_lbl = std::make_shared<TextWidget>(sz_buf, textSize(TextRole::Caption));
                            s_lbl->setColor(ThemeRole::TextSecondary);

                            auto pool_row = std::make_shared<FlexRow>(
                                std::vector<std::shared_ptr<Widget>>{ n_lbl, s_lbl, h_lbl });
                            pool_row->setCrossAxisAlignment(CrossAxisAlignment::Center);
                            pool_row->setFixedSize(0.0f, 28.0f);
                            pool_row->setPadding(6.0f);
                            pool_row->setGap(6.0f);
                            pool_row->setBackgroundColor(ThemeRole::Surface);
                            pc2->addChild(pool_row);

                            if (pg.has_more_) {
                                if (*fetch_pool) (*fetch_pool)(page + 1);
                            }
                        });
                };
                (*fetch_pool)(0);

                // Refresh current disk's partitions if one is selected
                if (!selected_disk->empty() && *refresh_partitions)
                    (*refresh_partitions)();
            };

            // ── Initial load ──────────────────────────────────────────────────
            if (*refresh_all) (*refresh_all)();

            // ── XBus broadcasts: a disk changed here, or a stick came, went or was opened elsewhere ──
            xbus.OnBroadcast([refresh_all](const XBusMessage& msg) {
                const std::string_view from(msg.service_name_, strnlen(msg.service_name_, sizeof(msg.service_name_)));
                if ((from == "com.freebsdx.Disk" && msg.opcode_ == static_cast<uint32_t>(DiskOpcode::DiskChanged)) ||
                    (from == "com.freebsdx.Sticks" && msg.opcode_ == static_cast<uint32_t>(StickOpcode::Changed))) {
                    if (*refresh_all) (*refresh_all)();
                }
            });
        });
}
