// SPDX-License-Identifier: MIT
// Original Kavrune desktop implementation. No third-party application UI code.
#include "kavrune/core.hpp"
#include "kavrune/storage.hpp"
#include "kavrune/device_selection.hpp"
#include "kavrune/version.hpp"
// Keep the API compatible with the Ubuntu 24.04 libadwaita baseline.
#define ADW_VERSION_MIN_REQUIRED ADW_VERSION_1_4
#include <adwaita.h>
#include <glib/gi18n.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <clocale>
#include <cstdio>
#include <functional>
#include <filesystem>
#include <iomanip>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace kavrune;
namespace {
using Fn = std::function<void()>;
GtkWidget* label(const std::string& text, const char* css = nullptr) {
    auto* w = gtk_label_new(text.c_str());
    gtk_label_set_xalign(GTK_LABEL(w), 0);
    gtk_label_set_wrap(GTK_LABEL(w), TRUE);
    gtk_label_set_wrap_mode(GTK_LABEL(w), PANGO_WRAP_WORD_CHAR);
    if (css) gtk_widget_add_css_class(w, css);
    return w;
}
GtkWidget* box(GtkOrientation orientation, int spacing) { return gtk_box_new(orientation, spacing); }
void append(GtkWidget* parent, GtkWidget* child) { gtk_box_append(GTK_BOX(parent), child); }
void click(GtkWidget* widget, Fn fn) {
    auto* callback = new Fn(std::move(fn));
    g_signal_connect_data(widget, "clicked", G_CALLBACK(+[](GtkButton*, gpointer p) { (*static_cast<Fn*>(p))(); }), callback,
        +[](gpointer p, GClosure*) { delete static_cast<Fn*>(p); }, G_CONNECT_DEFAULT);
}
GtkWidget* button(const char* text, const char* css = nullptr) {
    auto* w = gtk_button_new_with_label(text);
    if (css) gtk_widget_add_css_class(w, css);
    return w;
}
void accessible_name(GtkWidget* widget, const char* text) {
    gtk_accessible_update_property(GTK_ACCESSIBLE(widget), GTK_ACCESSIBLE_PROPERTY_LABEL, text, -1);
}
GtkWidget* field_label(const char* text, GtkWidget* widget) {
    auto* title = gtk_label_new_with_mnemonic(text);
    gtk_label_set_xalign(GTK_LABEL(title), 0); gtk_label_set_wrap(GTK_LABEL(title), TRUE);
    gtk_label_set_mnemonic_widget(GTK_LABEL(title), widget);
    gtk_widget_add_css_class(title, "card-title");
    accessible_name(widget, gtk_label_get_text(GTK_LABEL(title)));
    gtk_accessible_update_relation(GTK_ACCESSIBLE(widget), GTK_ACCESSIBLE_RELATION_LABELLED_BY, title, nullptr, -1);
    return title;
}
std::string base_name(const std::string& path) { const auto at = path.find_last_of('/'); return at == std::string::npos ? path : path.substr(at + 1); }
const char* image_issue_heading(ImageIssue issue) {
    switch (issue) {
    case ImageIssue::incomplete: return _("Download not finished");
    case ImageIssue::compressed: return _("Extract this download first");
    case ImageIssue::container: return _("Convert this disk image first");
    case ImageIssue::malformed: return _("Check this download");
    case ImageIssue::unrecognized: return _("Choose a disk image");
    case ImageIssue::inspection_limit: return _("Image needs another creation method");
    }
    return _("Check this image");
}
bool same_source(const Image& first, const Image& second) {
    return first.inode == second.inode && first.device == second.device && first.size == second.size &&
        first.mtime_sec == second.mtime_sec && first.mtime_nsec == second.mtime_nsec &&
        first.ctime_sec == second.ctime_sec && first.ctime_nsec == second.ctime_nsec;
}
std::string format_exact_bytes(uint64_t bytes) {
    const std::string digits = std::to_string(bytes);
    std::string grouped;
    grouped.reserve(digits.size() + digits.size() / 3);
    for (size_t i = 0; i < digits.size(); ++i) {
        if (i > 0 && (digits.size() - i) % 3 == 0) grouped += ',';
        grouped += digits[i];
    }
    return grouped + " bytes";
}
std::string device_model_label(const Device& d) {
    std::string product = d.vendor;
    if (!d.model.empty()) {
        if (!product.empty()) product += ' ';
        product += d.model;
    }
    return product.empty() ? std::string(_("External USB drive")) : product;
}
std::string identity_text(const Device& d) {
    std::string text = d.path + "  ·  " + human_size(d.size) + " (" + format_exact_bytes(d.size) + ")  ·  " +
        (d.connection.empty() ? _("External storage") : d.connection);
    if (!d.usb_port.empty()) text += "\n" + std::string(_("USB port: ")) + d.usb_port;
    if (!d.usb_vid.empty() && !d.usb_pid.empty()) text += "  ·  VID:PID " + d.usb_vid + ":" + d.usb_pid;
    text += "\n" + std::string(_("Serial: ")) +
        (d.serial_missing ? _("not reported (pinned by USB port, VID:PID, and size)") : d.serial);
    if (!d.mount_points.empty())
        text += "\n" + std::to_string(d.mount_points.size()) + _(" mounted volume(s); they will be unmounted.");
    return text;
}
struct UniqueFd {
    int fd;
    explicit UniqueFd(int f) : fd(f) {}
    ~UniqueFd() { if (fd >= 0) close(fd); }
    UniqueFd(const UniqueFd&) = delete;
};
// Legal documents are compiled into the application: reading them never opens
// a browser, depends on the installation prefix, or starts a storage operation.
struct LegalViewer {
    GtkWidget *window = nullptr, *documents = nullptr, *search = nullptr, *body = nullptr, *status = nullptr;
    static constexpr const char* filenames[] = {"TERMS.md", "PRIVACY.md", "DISCLAIMER.md", "LICENSE", "THIRD_PARTY_LICENSES.md", "SUPPORT.md"};

    void find(bool backwards = false, bool next = false) {
        auto* buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(body));
        const char* query = gtk_editable_get_text(GTK_EDITABLE(search));
        GtkTextIter start, end, match_start, match_end;
        gtk_text_buffer_get_bounds(buffer, &start, &end);
        if (!*query) {
            gtk_text_buffer_place_cursor(buffer, &start);
            gtk_label_set_text(GTK_LABEL(status), _("Read these documents offline. Select text to copy it."));
            return;
        }
        GtkTextIter from = backwards ? end : start;
        if (next) {
            GtkTextIter selection_start, selection_end;
            if (gtk_text_buffer_get_selection_bounds(buffer, &selection_start, &selection_end))
                from = backwards ? selection_start : selection_end;
        }
        const auto flags = static_cast<GtkTextSearchFlags>(GTK_TEXT_SEARCH_TEXT_ONLY | GTK_TEXT_SEARCH_CASE_INSENSITIVE);
        bool found = backwards ? gtk_text_iter_backward_search(&from, query, flags, &match_start, &match_end, nullptr) :
            gtk_text_iter_forward_search(&from, query, flags, &match_start, &match_end, nullptr);
        if (!found && next) {
            from = backwards ? end : start;
            found = backwards ? gtk_text_iter_backward_search(&from, query, flags, &match_start, &match_end, nullptr) :
                gtk_text_iter_forward_search(&from, query, flags, &match_start, &match_end, nullptr);
        }
        if (found) {
            gtk_text_buffer_select_range(buffer, &match_start, &match_end);
            gtk_text_view_scroll_to_iter(GTK_TEXT_VIEW(body), &match_start, 0.15, FALSE, 0, 0);
            gtk_label_set_text(GTK_LABEL(status), _("Match selected. Use the arrows or Enter to find another."));
        } else {
            gtk_text_buffer_place_cursor(buffer, &start);
            gtk_label_set_text(GTK_LABEL(status), _("No matching text in this document."));
        }
    }
    void load() {
        const auto index = gtk_drop_down_get_selected(GTK_DROP_DOWN(documents));
        if (index >= G_N_ELEMENTS(filenames)) return;
        const std::string path = std::string("/org/kavrune/Kavrune/legal/") + filenames[index];
        GError* error = nullptr;
        GBytes* bytes = g_resources_lookup_data(path.c_str(), G_RESOURCE_LOOKUP_FLAGS_NONE, &error);
        auto* buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(body));
        if (bytes) {
            gsize length = 0; const auto* data = static_cast<const char*>(g_bytes_get_data(bytes, &length));
            if (g_utf8_validate(data, static_cast<gssize>(length), nullptr))
                gtk_text_buffer_set_text(buffer, data, static_cast<int>(length));
            else gtk_text_buffer_set_text(buffer, _("This document could not be read. See the legal files included with your application package."), -1);
            g_bytes_unref(bytes);
        } else {
            gtk_text_buffer_set_text(buffer, _("This document is unavailable. See the legal files included with your application package."), -1);
            g_clear_error(&error);
        }
        find();
        GtkTextIter first; gtk_text_buffer_get_start_iter(buffer, &first);
        if (!*gtk_editable_get_text(GTK_EDITABLE(search))) gtk_text_view_scroll_to_iter(GTK_TEXT_VIEW(body), &first, 0, FALSE, 0, 0);
    }
    static GtkWidget* create(GtkWindow* parent) {
        auto* viewer = new LegalViewer;
        auto* dialog = adw_window_new(); viewer->window = dialog;
        g_object_set_data_full(G_OBJECT(dialog), "kavrune-legal-viewer", viewer, +[](gpointer data) { delete static_cast<LegalViewer*>(data); });
        gtk_window_set_title(GTK_WINDOW(dialog), _("Legal & privacy"));
        gtk_window_set_default_size(GTK_WINDOW(dialog), 700, 650);
        gtk_widget_set_size_request(dialog, 340, 360);
        gtk_window_set_transient_for(GTK_WINDOW(dialog), parent);
        gtk_window_set_destroy_with_parent(GTK_WINDOW(dialog), TRUE);
        gtk_window_set_modal(GTK_WINDOW(dialog), TRUE);
        auto* outer = box(GTK_ORIENTATION_VERTICAL, 0);
        auto* header = adw_header_bar_new();
        adw_header_bar_set_title_widget(ADW_HEADER_BAR(header), adw_window_title_new(_("Legal & privacy"), _("Included with Kavrune · available offline")));
        append(outer, header);
        auto* content = box(GTK_ORIENTATION_VERTICAL, 12);
        gtk_widget_set_margin_start(content, 16); gtk_widget_set_margin_end(content, 16);
        gtk_widget_set_margin_top(content, 12); gtk_widget_set_margin_bottom(content, 16);
        gtk_widget_set_vexpand(content, TRUE); append(outer, content);
        const char* titles[] = {_("Terms of use"), _("Privacy notice"), _("Disclaimer & no warranty"), _("MIT license"), _("Third-party notices"), _("Support & recovery"), nullptr};
        viewer->documents = gtk_drop_down_new_from_strings(titles);
        auto* document_label = gtk_label_new_with_mnemonic(_("_Document")); gtk_label_set_xalign(GTK_LABEL(document_label), 0);
        gtk_label_set_mnemonic_widget(GTK_LABEL(document_label), viewer->documents);
        append(content, document_label); append(content, viewer->documents);
        auto* row = box(GTK_ORIENTATION_HORIZONTAL, 6);
        viewer->search = gtk_search_entry_new(); gtk_widget_set_hexpand(viewer->search, TRUE);
        g_object_set(viewer->search, "placeholder-text", _("Find in this document…"), nullptr);
        gtk_accessible_update_property(GTK_ACCESSIBLE(viewer->search), GTK_ACCESSIBLE_PROPERTY_LABEL, _("Find in this document"), -1);
        append(row, viewer->search);
        auto* previous = gtk_button_new_from_icon_name("go-up-symbolic"); gtk_widget_set_tooltip_text(previous, _("Previous match"));
        auto* next = gtk_button_new_from_icon_name("go-down-symbolic"); gtk_widget_set_tooltip_text(next, _("Next match"));
        gtk_accessible_update_property(GTK_ACCESSIBLE(previous), GTK_ACCESSIBLE_PROPERTY_LABEL, _("Previous match"), -1);
        gtk_accessible_update_property(GTK_ACCESSIBLE(next), GTK_ACCESSIBLE_PROPERTY_LABEL, _("Next match"), -1);
        click(previous, [viewer] { viewer->find(true, true); }); click(next, [viewer] { viewer->find(false, true); });
        append(row, previous); append(row, next); append(content, row);
        viewer->body = gtk_text_view_new(); gtk_text_view_set_editable(GTK_TEXT_VIEW(viewer->body), FALSE);
        gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(viewer->body), GTK_WRAP_WORD_CHAR);
        gtk_text_view_set_left_margin(GTK_TEXT_VIEW(viewer->body), 14); gtk_text_view_set_right_margin(GTK_TEXT_VIEW(viewer->body), 14);
        gtk_text_view_set_top_margin(GTK_TEXT_VIEW(viewer->body), 14); gtk_text_view_set_bottom_margin(GTK_TEXT_VIEW(viewer->body), 14);
        gtk_accessible_update_property(GTK_ACCESSIBLE(viewer->body), GTK_ACCESSIBLE_PROPERTY_LABEL, _("Legal document text"), -1);
        auto* scroll = gtk_scrolled_window_new(); gtk_widget_set_vexpand(scroll, TRUE);
        gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
        gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), viewer->body); gtk_widget_add_css_class(scroll, "card"); append(content, scroll);
        viewer->status = label("", "card-caption"); append(content, viewer->status);
        auto* close = button(_("Close"), "secondary-button"); gtk_widget_set_halign(close, GTK_ALIGN_END);
        click(close, [dialog] { gtk_window_close(GTK_WINDOW(dialog)); }); append(content, close);
        g_signal_connect(viewer->documents, "notify::selected", G_CALLBACK(+[](GObject*, GParamSpec*, gpointer data) { static_cast<LegalViewer*>(data)->load(); }), viewer);
        g_signal_connect(viewer->search, "search-changed", G_CALLBACK(+[](GtkSearchEntry*, gpointer data) { static_cast<LegalViewer*>(data)->find(); }), viewer);
        g_signal_connect(viewer->search, "activate", G_CALLBACK(+[](GtkSearchEntry*, gpointer data) { static_cast<LegalViewer*>(data)->find(false, true); }), viewer);
        g_signal_connect(viewer->search, "next-match", G_CALLBACK(+[](GtkSearchEntry*, gpointer data) { static_cast<LegalViewer*>(data)->find(false, true); }), viewer);
        g_signal_connect(viewer->search, "previous-match", G_CALLBACK(+[](GtkSearchEntry*, gpointer data) { static_cast<LegalViewer*>(data)->find(true, true); }), viewer);
        g_signal_connect(viewer->search, "stop-search", G_CALLBACK(+[](GtkSearchEntry* entry, gpointer data) {
            if (*gtk_editable_get_text(GTK_EDITABLE(entry))) gtk_editable_set_text(GTK_EDITABLE(entry), "");
            else gtk_window_close(GTK_WINDOW(static_cast<LegalViewer*>(data)->window));
        }), viewer);
        // These standard reader shortcuts remain local to this window.
        auto* keys = gtk_event_controller_key_new();
        g_signal_connect(keys, "key-pressed", G_CALLBACK(+[](GtkEventControllerKey*, guint key, guint, GdkModifierType modifiers, gpointer data) -> gboolean {
            auto* self = static_cast<LegalViewer*>(data);
            if ((modifiers & GDK_CONTROL_MASK) && (key == GDK_KEY_f || key == GDK_KEY_F)) { gtk_widget_grab_focus(self->search); return TRUE; }
            if (key == GDK_KEY_Escape && !(modifiers & (GDK_CONTROL_MASK | GDK_ALT_MASK | GDK_SHIFT_MASK))) {
                if (*gtk_editable_get_text(GTK_EDITABLE(self->search))) gtk_editable_set_text(GTK_EDITABLE(self->search), "");
                else gtk_window_close(GTK_WINDOW(self->window));
                return TRUE;
            }
            return FALSE;
        }), viewer);
        gtk_widget_add_controller(dialog, keys);
        adw_window_set_content(ADW_WINDOW(dialog), outer); viewer->load(); return dialog;
    }
};
class Desktop : public std::enable_shared_from_this<Desktop> {
    friend struct DesktopUiTest;
    AdwApplication* app_;
    GtkWidget *window_ = nullptr, *stack_ = nullptr, *sidebar_ = nullptr, *split_ = nullptr, *navigation_ = nullptr;
    GtkWidget *progress_card_ = nullptr, *progress_bar_ = nullptr, *progress_title_ = nullptr, *progress_detail_ = nullptr, *cancel_button_ = nullptr, *progress_spinner_ = nullptr;
    GtkWidget *progress_technical_ = nullptr, *progress_expander_ = nullptr;
    GtkWidget *source_name_ = nullptr, *source_description_ = nullptr, *source_size_ = nullptr, *image_hash_ = nullptr, *source_technical_ = nullptr;
    GtkWidget *create_hint_ = nullptr, *review_text_ = nullptr, *image_status_ = nullptr;
    GtkWidget *check_name_ = nullptr, *check_result_ = nullptr, *expected_ = nullptr, *algorithm_ = nullptr, *copy_hash_ = nullptr;
    GtkWidget *create_ = nullptr, *format_ = nullptr, *backup_ = nullptr, *scan_ = nullptr, *check_ = nullptr;
    GtkWidget *scheme_ = nullptr, *filesystem_ = nullptr, *volume_label_ = nullptr, *format_hint_ = nullptr, *activity_view_ = nullptr, *device_status_ = nullptr;
    GtkWidget* legal_access_ = nullptr;
    GtkWidget *activity_status_ = nullptr, *activity_reload_ = nullptr, *activity_export_ = nullptr, *activity_clear_ = nullptr, *copy_diagnostics_ = nullptr;
    std::vector<GtkWidget*> persistent_labels_;
    GtkStringList* device_model_ = nullptr;
    std::vector<GtkWidget*> controls_, dropdowns_, device_details_, device_technical_, device_empty_, device_rows_, device_serial_warnings_;
    std::vector<Device> devices_, all_discovered_devices_;
    std::optional<SelfTestResult> last_self_test_;
    Image image_;
    std::string digest_, digest_algorithm_ = "sha256", source_issue_hint_;
    std::string device_report_;
    bool log_warning_shown_ = false;
    bool activity_saving_ = false;
    bool checksum_failed_ = false;
    std::atomic_bool alive_{true};
    std::shared_ptr<std::atomic_bool> cancel_ = std::make_shared<std::atomic_bool>(false);
    bool busy_ = false, can_cancel_ = false, refreshing_ = false, syncing_selection_ = false, close_after_ = false;
    guint timer_ = 0;
    guint progress_timer_ = 0;
    guint copy_feedback_timer_ = 0;
    GtkSettings* settings_ = nullptr;
    gulong motion_changed_ = 0;
    guint inhibit_cookie_ = 0;
    bool animations_enabled_ = true;
    static constexpr int activity_char_limit_ = 128 * 1024;
    uint64_t operation_id_ = 0;
    Progress progress_current_;
    bool progress_indeterminate_ = false, progress_test_files_ = false, progress_usb_creation_ = false;
    std::chrono::steady_clock::time_point progress_started_, progress_stage_started_;
    unsigned selected_ = GTK_INVALID_LIST_POSITION;

    void post(Fn fn) {
        auto* call = new Fn(std::move(fn));
        // Attaching an idle source always dispatches on the GTK main thread.
        // g_main_context_invoke can run directly on a worker that acquires the context.
        auto* source = g_idle_source_new();
        g_source_set_callback(source, +[](gpointer data) -> gboolean {
            (*static_cast<Fn*>(data))(); return G_SOURCE_REMOVE;
        }, call, +[](gpointer data) { delete static_cast<Fn*>(data); });
        g_source_attach(source, g_main_context_default()); g_source_unref(source);
    }
    GtkWidget* control(GtkWidget* w) { controls_.push_back(w); return w; }
    GtkWidget* hero(const char* eyebrow, const char* title, const char* subtitle) {
        auto* v = box(GTK_ORIENTATION_VERTICAL, 9);
        append(v, label(eyebrow, "eyebrow")); append(v, label(title, "hero-title")); append(v, label(subtitle, "hero-subtitle"));
        gtk_widget_set_margin_bottom(v, 7); return v;
    }
    GtkWidget* card(const char* number, const char* title, const char* subtitle, GtkWidget** contents) {
        auto* outer = box(GTK_ORIENTATION_VERTICAL, 14); gtk_widget_add_css_class(outer, "step-card");
        auto* top = box(GTK_ORIENTATION_HORIZONTAL, 13);
        auto* n = label(number, "step-number"); gtk_widget_set_valign(n, GTK_ALIGN_START); append(top, n);
        auto* titles = box(GTK_ORIENTATION_VERTICAL, 4); gtk_widget_set_hexpand(titles, TRUE);
        append(titles, label(title, "card-title")); if (subtitle) append(titles, label(subtitle, "card-caption")); append(top, titles); append(outer, top);
        *contents = box(GTK_ORIENTATION_VERTICAL, 10); append(outer, *contents); return outer;
    }
    GtkWidget* note(const char* text, bool warning = false) {
        auto* row = box(GTK_ORIENTATION_HORIZONTAL, 12); gtk_widget_add_css_class(row, warning ? "warning-note" : "safety-note");
        auto* icon = gtk_image_new_from_icon_name(warning ? "dialog-warning-symbolic" : "emblem-ok-symbolic");
        gtk_widget_set_valign(icon, GTK_ALIGN_START); if (!warning) gtk_widget_add_css_class(icon, "safety-icon");
        append(row, icon); auto* t = label(text, "card-caption"); gtk_widget_set_hexpand(t, TRUE); append(row, t); return row;
    }
    GtkWidget* page(const char* name) {
        auto* v = box(GTK_ORIENTATION_VERTICAL, 18); gtk_widget_add_css_class(v, "page-content");
        auto* clamp = adw_clamp_new(); adw_clamp_set_maximum_size(ADW_CLAMP(clamp), 830); adw_clamp_set_tightening_threshold(ADW_CLAMP(clamp), 640); adw_clamp_set_child(ADW_CLAMP(clamp), v);
        auto* scroll = gtk_scrolled_window_new(); gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
        gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), clamp); gtk_widget_set_vexpand(scroll, TRUE);
        gtk_stack_add_named(GTK_STACK(stack_), scroll, name); return v;
    }
    GtkWidget* target_card(const char* number = "2") {
        GtkWidget* contents; auto* outer = card(number, _("Plug in and select your USB"), _("Choose the USB you want to use. Check its name and size carefully."), &contents);
        auto* empty = box(GTK_ORIENTATION_HORIZONTAL, 12); gtk_widget_add_css_class(empty, "empty-state");
        auto* icon = gtk_image_new_from_icon_name("drive-removable-media-symbolic"); gtk_image_set_pixel_size(GTK_IMAGE(icon), 32); append(empty, icon);
        auto* text = box(GTK_ORIENTATION_VERTICAL, 4); gtk_widget_set_hexpand(text, TRUE);
        append(text, label(_("Insert a USB drive"), "card-title"));
        append(text, label(_("Eligible external drives appear here. Protected or unsupported drives are hidden; see Activity for the reason."), "card-caption")); append(empty, text); append(contents, empty); device_empty_.push_back(empty);
        auto* row = box(GTK_ORIENTATION_HORIZONTAL, 10);
        auto* drop = control(gtk_drop_down_new(G_LIST_MODEL(g_object_ref(device_model_)), nullptr));
        auto* title = field_label(_("_USB drive"), drop); persistent_labels_.push_back(title); append(contents, title);
        gtk_drop_down_set_enable_search(GTK_DROP_DOWN(drop), TRUE); gtk_widget_set_hexpand(drop, TRUE); gtk_widget_add_css_class(drop, "device-dropdown");
        gtk_widget_set_tooltip_text(drop, _("External destination drive")); dropdowns_.push_back(drop);
        g_signal_connect(drop, "notify::selected", G_CALLBACK(+[](GObject* o, GParamSpec*, gpointer data) {
            auto* self = static_cast<Desktop*>(data); if (self->syncing_selection_) return;
            const auto index = kavrune::ui::selection_index(gtk_drop_down_get_selected(GTK_DROP_DOWN(o)), self->devices_.size());
            self->selected_ = index ? static_cast<unsigned>(*index) : GTK_INVALID_LIST_POSITION;
            self->sync_selection(); self->update_controls();
        }), this);
        append(row, drop); append(contents, row); device_rows_.push_back(row);
        auto* details = label(_("Select your USB from the list."), "card-caption"); gtk_label_set_selectable(GTK_LABEL(details), TRUE); device_details_.push_back(details); append(contents, details);
        auto* serial_warning = note(_("This USB drive reports no hardware serial number. It is pinned by physical USB port, vendor/product ID (VID:PID), and exact capacity instead."), true);
        gtk_widget_set_visible(serial_warning, FALSE); device_serial_warnings_.push_back(serial_warning); append(contents, serial_warning);
        auto* bottom = box(GTK_ORIENTATION_HORIZONTAL, 10);
        auto* expander = gtk_expander_new(_("Drive details")); gtk_widget_set_hexpand(expander, TRUE);
        auto* technical = label(_("Select a drive to see its device path and serial number."), "technical-text"); gtk_label_set_selectable(GTK_LABEL(technical), TRUE);
        device_technical_.push_back(technical); gtk_expander_set_child(GTK_EXPANDER(expander), technical); append(bottom, expander);
        auto* refresh = control(button(_("Refresh"), "secondary-button")); gtk_widget_set_tooltip_text(refresh, _("Refresh connected drives"));
        click(refresh, [this] { refresh_devices(); }); append(bottom, refresh); append(contents, bottom); return outer;
    }
    GtkWidget* action_row(GtkWidget* primary, const char* hint) {
        auto* row = box(GTK_ORIENTATION_HORIZONTAL, 12); auto* t = label(hint, "card-caption"); gtk_widget_set_hexpand(t, TRUE);
        append(row, t); append(row, primary); gtk_widget_set_valign(primary, GTK_ALIGN_CENTER); return row;
    }
    const Device* selected_device() const { return selected_ < devices_.size() ? &devices_[selected_] : nullptr; }
    FormatOptions format_options() const {
        FormatOptions options;
        options.scheme = gtk_drop_down_get_selected(GTK_DROP_DOWN(scheme_)) ? "mbr" : "gpt";
        const auto filesystem = gtk_drop_down_get_selected(GTK_DROP_DOWN(filesystem_));
        options.filesystem = filesystem == 1 ? "exfat" : filesystem == 2 ? "ext4" : "vfat";
        options.label = gtk_editable_get_text(GTK_EDITABLE(volume_label_));
        return options;
    }
    void sync_selection() {
        syncing_selection_ = true;
        const auto row = kavrune::ui::selection_row(selected_ < devices_.size() ? std::optional<size_t>(selected_) : std::nullopt, devices_.size());
        for (auto* w : dropdowns_) gtk_drop_down_set_selected(GTK_DROP_DOWN(w), row);
        const auto* d = selected_device();
        std::string text = d ? _("Selected: ") + device_model_label(*d) + " · " + human_size(d->size) +
            (!d->usb_port.empty() ? " · " + std::string(_("USB port ")) + d->usb_port : "") :
            devices_.empty() ? "" : _("Select your USB from the list. Kavrune never chooses a drive for you.");
        for (auto* w : device_details_) gtk_label_set_text(GTK_LABEL(w), text.c_str());
        for (auto* w : device_technical_) gtk_label_set_text(GTK_LABEL(w), d ? identity_text(*d).c_str() : _("No drive selected."));
        for (auto* w : device_serial_warnings_) gtk_widget_set_visible(w, d && d->serial_missing);
        for (auto* w : device_empty_) gtk_widget_set_visible(w, devices_.empty());
        for (auto* w : device_rows_) gtk_widget_set_visible(w, !devices_.empty());
        syncing_selection_ = false;
    }
    void update_controls() {
        const bool idle = !busy_ && !activity_saving_;
        for (auto* w : controls_) gtk_widget_set_sensitive(w, idle);
        const auto* d = selected_device(); const bool target = d && d->eligible();
        const bool ready = idle && target && image_.raw_writable && image_.size && image_.size <= d->size && !checksum_failed_;
        gtk_widget_set_sensitive(create_, ready);
        bool format_valid = false;
        std::string format_hint = target ? _("Ready to erase and prepare this USB for ordinary files.") : _("Choose a USB drive above to continue.");
        if (target) {
            try { validate_format_options(format_options(), d->size); format_valid = true; }
            catch (const Error& error) { format_hint = error.what(); }
        }
        gtk_label_set_text(GTK_LABEL(format_hint_), format_hint.c_str());
        gtk_widget_set_sensitive(format_, idle && target && format_valid); gtk_widget_set_sensitive(backup_, idle && target); gtk_widget_set_sensitive(scan_, idle && target);
        gtk_widget_set_sensitive(check_, idle && !image_.path.empty()); gtk_widget_set_sensitive(cancel_button_, busy_ && can_cancel_);
        gtk_widget_set_sensitive(copy_hash_, idle && !digest_.empty());
        gtk_widget_set_visible(cancel_button_, busy_);
        for (auto* w : {activity_reload_, activity_export_, activity_clear_}) if (w) gtk_widget_set_sensitive(w, idle);
        if (!image_.path.empty()) {
            gtk_label_set_text(GTK_LABEL(image_status_), busy_ ? _("Operation in progress") : checksum_failed_ ? _("Checksum mismatch — blocked") : image_.raw_writable ? (image_.bootable ? _("Ready to write") : _("Check image source")) : image_.kind == "Checksum-only file" ? _("Checksum only") : _("Different creation method needed"));
            gtk_widget_remove_css_class(image_status_, "success"); gtk_widget_remove_css_class(image_status_, "warning");
            if (!busy_) gtk_widget_add_css_class(image_status_, !checksum_failed_ && image_.raw_writable && image_.bootable ? "success" : "warning");
        }
        std::string hint;
        if (activity_saving_) hint = _("Wait for diagnostics to finish saving before starting another operation.");
        else if (busy_) hint = _("Wait for the current operation to finish, or cancel it.");
        else if (image_.path.empty()) hint = source_issue_hint_.empty() ? _("Next: choose your operating system image in step 1.") : source_issue_hint_;
        else if (!image_.raw_writable) hint = image_.kind == "Checksum-only file" ? _("This file can be checked, but cannot create a USB. Choose a complete USB-ready system image in step 1.") : _("This image needs a different USB creation method. See the explanation in step 1. You can still check its checksum.");
        else if (checksum_failed_) hint = _("The checksum did not match. Choose the image again or compare it with the correct publisher checksum before continuing.");
        else if (devices_.empty()) hint = _("Next: insert a USB drive. Then select it in step 2.");
        else if (!target) hint = _("Next: select your USB in step 2.");
        else if (image_.size > d->size) hint = _("This USB is too small. Select a larger drive.");
        else hint = _("Ready. Back up anything on this USB before continuing.");
        gtk_label_set_text(GTK_LABEL(create_hint_), hint.c_str());
        gtk_widget_set_tooltip_text(create_, hint.c_str());
        const std::string review = d && !image_.path.empty() ? image_.name + " → " + (d->model.empty() ? _("External drive") : d->model) + " (" + human_size(d->size) + ")" : _("Your image and USB will appear here when both are selected.");
        gtk_label_set_text(GTK_LABEL(review_text_), review.c_str());
    }
    void record(const std::string& text, LogLevel level = LogLevel::info) {
        std::string log_warning;
        try { log_event(text, level); }
        catch (const std::exception& error) {
            if (!log_warning_shown_) { log_warning = std::string(_("Local log unavailable: ")) + error.what() + "\n"; log_warning_shown_ = true; }
        }
        auto* buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(activity_view_)); GtkTextIter end;
        gtk_text_buffer_get_end_iter(buffer, &end); GDateTime* now = g_date_time_new_now_local(); gchar* clock = g_date_time_format(now, "%H:%M:%S");
        const std::string line = log_warning + std::string(clock) + "  " + text + "\n"; g_free(clock); g_date_time_unref(now);
        gchar* valid = g_utf8_make_valid(line.data(), static_cast<gssize>(line.size()));
        gtk_text_buffer_insert(buffer, &end, valid, -1); g_free(valid);
        trim_activity();
    }
    void trim_activity() {
        auto* buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(activity_view_));
        const int excess = gtk_text_buffer_get_char_count(buffer) - activity_char_limit_;
        if (excess <= 0) return;
        GtkTextIter start, keep;
        gtk_text_buffer_get_start_iter(buffer, &start); gtk_text_buffer_get_iter_at_offset(buffer, &keep, excess);
        gtk_text_iter_forward_line(&keep); gtk_text_buffer_delete(buffer, &start, &keep);
    }
    void load_activity() {
        if (!alive_ || busy_ || activity_saving_) return;
        try {
            const auto saved = read_diagnostics();
            gchar* valid = g_utf8_make_valid(saved.data(), static_cast<gssize>(saved.size()));
            gtk_text_buffer_set_text(gtk_text_view_get_buffer(GTK_TEXT_VIEW(activity_view_)), valid, -1); g_free(valid);
            trim_activity();
            gtk_label_set_text(GTK_LABEL(activity_status_), _("Saved diagnostics loaded from this computer. Older activity may be removed by retention limits."));
        } catch (const std::exception& error) {
            gtk_label_set_text(GTK_LABEL(activity_status_), (_("Saved diagnostics could not be read. ") + std::string(error.what())).c_str());
        }
    }
    void clear_activity() {
        if (!alive_ || busy_ || activity_saving_) return;
        try {
            clear_diagnostics();
            gtk_text_buffer_set_text(gtk_text_view_get_buffer(GTK_TEXT_VIEW(activity_view_)), "", 0);
            gtk_label_set_text(GTK_LABEL(activity_status_), _("Saved and displayed activity cleared. Future operations create new activity. Exported copies are unchanged."));
        } catch (const std::exception& error) {
            gtk_label_set_text(GTK_LABEL(activity_status_), (_("Activity could not be cleared. ") + std::string(error.what())).c_str());
        }
    }
    GtkWidget* clear_activity_dialog() {
        if (!alive_ || busy_ || activity_saving_) return nullptr;
        auto* dialog = adw_message_dialog_new(GTK_WINDOW(window_), _("Clear saved activity?"),
            _("Remove Kavrune's saved diagnostics and the activity shown here. This does not change USB contents, images, backups, or copies you previously exported."));
        adw_message_dialog_add_response(ADW_MESSAGE_DIALOG(dialog), "cancel", _("Keep activity"));
        adw_message_dialog_add_response(ADW_MESSAGE_DIALOG(dialog), "clear", _("Clear activity"));
        adw_message_dialog_set_response_appearance(ADW_MESSAGE_DIALOG(dialog), "clear", ADW_RESPONSE_DESTRUCTIVE);
        adw_message_dialog_set_default_response(ADW_MESSAGE_DIALOG(dialog), "cancel");
        adw_message_dialog_set_close_response(ADW_MESSAGE_DIALOG(dialog), "cancel");
        auto* self = new std::shared_ptr<Desktop>(shared_from_this());
        g_signal_connect_data(dialog, "response", G_CALLBACK(+[](AdwMessageDialog*, const char* response, gpointer data) {
            const auto desktop = *static_cast<std::shared_ptr<Desktop>*>(data);
            if (desktop->alive_ && !desktop->busy_ && !desktop->activity_saving_ && std::string(response) == "clear") desktop->clear_activity();
        }), self, +[](gpointer data, GClosure*) { delete static_cast<std::shared_ptr<Desktop>*>(data); }, G_CONNECT_DEFAULT);
        return dialog;
    }
    void export_activity(const std::string& destination) {
        if (!alive_ || busy_ || activity_saving_) return;
        activity_saving_ = true; update_controls();
        gtk_label_set_text(GTK_LABEL(activity_status_), _("Saving diagnostics to a new local file. Existing files will be kept."));
        // The destination can be a slow filesystem; keep even this bounded
        // export off GTK's main thread and keep the process alive until closed.
        auto self = shared_from_this(); g_application_hold(G_APPLICATION(app_));
        try { std::thread([self, destination] {
            std::string error;
            try { export_diagnostics(destination); } catch (const std::exception& failure) { error = failure.what(); }
            self->post([self, error] {
                self->activity_saving_ = false;
                g_application_release(G_APPLICATION(self->app_));
                if (!self->alive_) return;
                self->update_controls();
                const std::string status = error.empty() ? _("Diagnostics saved. Open and review the file before sharing; it may include file paths, drive names and serial numbers. Nothing was uploaded.") :
                    std::string(_("Diagnostics could not be saved. ")) + error + _(" Choose a new filename in a writable folder; existing files are never replaced.");
                gtk_label_set_text(GTK_LABEL(self->activity_status_), status.c_str());
            });
        }).detach(); } catch (const std::exception& error) {
            activity_saving_ = false; g_application_release(G_APPLICATION(app_)); update_controls();
            gtk_label_set_text(GTK_LABEL(activity_status_), (std::string(_("Could not start diagnostics export. ")) + error.what()).c_str());
        }
    }
    void save_activity() {
        if (!alive_ || busy_ || activity_saving_) return;
        auto* dialog = gtk_file_dialog_new(); gtk_file_dialog_set_title(dialog, _("Save diagnostics — review before sharing"));
        gtk_file_dialog_set_initial_name(dialog, "kavrune-diagnostics.txt");
        gtk_file_dialog_save(dialog, GTK_WINDOW(window_), nullptr, +[](GObject* source, GAsyncResult* result, gpointer data) {
            std::unique_ptr<std::shared_ptr<Desktop>> owner(static_cast<std::shared_ptr<Desktop>*>(data)); const auto self = *owner;
            GError* error = nullptr; GFile* file = gtk_file_dialog_save_finish(GTK_FILE_DIALOG(source), result, &error);
            if (!self->alive_) { g_clear_object(&file); g_clear_error(&error); return; }
            if (!file) {
                if (error && !g_error_matches(error, GTK_DIALOG_ERROR, GTK_DIALOG_ERROR_DISMISSED))
                    self->message(_("Could not choose a diagnostics file"), error->message);
                g_clear_error(&error); return;
            }
            char* path = g_file_get_path(file); g_object_unref(file);
            if (!path) { self->message(_("Local file required"), _("Choose a local folder to save your diagnostics.")); return; }
            std::string destination(path); g_free(path);
            if (self->busy_) { self->message(_("Wait for the operation to finish"), _("Save diagnostics after the current operation has stopped.")); return; }
            self->export_activity(destination);
        }, new std::shared_ptr<Desktop>(shared_from_this())); g_object_unref(dialog);
    }
    void report(const std::string& title, const std::string& detail, bool failed = false) {
        gtk_widget_set_visible(progress_card_, TRUE); gtk_label_set_text(GTK_LABEL(progress_title_), title.c_str()); gtk_label_set_text(GTK_LABEL(progress_detail_), detail.c_str());
        gtk_widget_remove_css_class(progress_card_, "error"); if (failed) gtk_widget_add_css_class(progress_card_, "error");
    }
    void technical_result(const std::string& detail) {
        gtk_label_set_text(GTK_LABEL(progress_technical_), detail.c_str());
        gtk_widget_set_visible(progress_expander_, !detail.empty());
    }
    static std::string elapsed_text(std::chrono::steady_clock::time_point start) {
        const auto seconds = std::max<int64_t>(0, std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - start).count());
        std::ostringstream value;
        value << seconds / 60 << ':' << std::setfill('0') << std::setw(2) << seconds % 60;
        return value.str();
    }
    void refresh_progress_detail() {
        const auto& p = progress_current_;
        const bool stopping = cancel_->load();
        std::ostringstream detail;
        if (p.stage == "Synchronizing") {
            if (progress_test_files_) detail << _("Saving the temporary test file. No USB is used or changed.");
            else if (progress_usb_creation_) {
                detail << _("Waiting for the USB to finish saving buffered data. Keep it connected.");
                if (!stopping) detail << ' ' << _("Verification comes next.");
            }
            else detail << _("Waiting for buffered data to finish saving. Keep the source and destination connected.");
            if (stopping) detail << ' ' << _("Cancellation will finish after saving stops safely.");
            detail << '\n' << _("Saving for ") << elapsed_text(progress_stage_started_) << _(" · Remaining time is not available.");
        } else if (stopping) {
            detail << _("Stopping safely. Keep the drive connected until the operation stops.");
        } else if (p.stage == "Complete" || p.stage == "Finishing" || p.stage == "Formatting complete") {
            detail << (progress_test_files_ ? _("Finishing the temporary-file checks. No USB was changed.") :
                       progress_usb_creation_ ? _("Written data has been checked. Refreshing and releasing the USB before reporting success. Keep it connected.") :
                       _("Finishing the operation and releasing its files. Please wait for the final result."));
        } else {
            const bool byte_stream = p.stage == "Writing" || p.stage == "Verifying" || p.stage == "Checksum" || p.stage == "Backing up" || p.stage == "Scanning" || p.stage == "Checking source" || p.stage == "Preparing test";
            if (byte_stream && p.total) detail << human_size(p.done) << " / " << human_size(p.total);
            if (byte_stream && p.bytes_per_second > 0) detail << "  ·  " << human_size(static_cast<uint64_t>(p.bytes_per_second)) << "/s";
            if (byte_stream && p.bytes_per_second > 0 && p.total > p.done) {
                const double remaining = static_cast<double>(p.total - p.done) / p.bytes_per_second;
                if (remaining < 60) detail << _("  ·  Less than a minute left in this step");
                else detail << _("  ·  About ") << static_cast<uint64_t>(remaining / 60) + 1 << _(" min left in this step");
            }
            if (progress_test_files_) detail << _("  ·  No USB is used or changed.");
            else if (p.stage == "Writing") detail << _("  ·  Keep the USB connected; saving and verification come next.");
            else if (p.stage == "Verifying") detail << _("  ·  Keep the USB connected until verification finishes.");
            else if (p.stage == "Preparing") detail << (!p.detail.empty() ? p.detail : _("Preparing and checking safety. Follow any system authorization prompt."));
            else if (!byte_stream) detail << _("Linux is preparing the USB. Keep it connected until this step finishes.");
        }
        detail << '\n' << _("Still working · Elapsed ") << elapsed_text(progress_started_);
        gtk_label_set_text(GTK_LABEL(progress_detail_), detail.str().c_str());
    }
    void update_motion() {
        if (!alive_) return;
        gboolean enabled = TRUE; g_object_get(settings_, "gtk-enable-animations", &enabled, nullptr);
        animations_enabled_ = enabled;
        if (stack_) gtk_stack_set_transition_type(GTK_STACK(stack_), animations_enabled_ ? GTK_STACK_TRANSITION_TYPE_CROSSFADE : GTK_STACK_TRANSITION_TYPE_NONE);
        if (!progress_spinner_) return;
        const bool spinning = busy_ && animations_enabled_;
        gtk_widget_set_visible(progress_spinner_, spinning);
        if (spinning) gtk_spinner_start(GTK_SPINNER(progress_spinner_));
        else {
            gtk_spinner_stop(GTK_SPINNER(progress_spinner_));
            // Leaving activity mode also removes an in-flight pulse when the
            // system preference changes during a save.
            const double fraction = gtk_progress_bar_get_fraction(GTK_PROGRESS_BAR(progress_bar_));
            gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(progress_bar_), 0);
            gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(progress_bar_), fraction);
        }
    }
    void protect_session() {
        if (inhibit_cookie_) return;
        inhibit_cookie_ = gtk_application_inhibit(GTK_APPLICATION(app_), GTK_WINDOW(window_),
            static_cast<GtkApplicationInhibitFlags>(GTK_APPLICATION_INHIBIT_SUSPEND | GTK_APPLICATION_INHIBIT_LOGOUT),
            _("Kavrune is using a file or USB. Wait for the operation to finish before suspending or signing out."));
    }
    void release_session() {
        if (inhibit_cookie_) { gtk_application_uninhibit(GTK_APPLICATION(app_), inhibit_cookie_); inhibit_cookie_ = 0; }
    }
    void apply_progress(const Progress& progress, bool uses_test_files = false) {
        if (!alive_ || !busy_) return;
        const auto now = std::chrono::steady_clock::now();
        if (progress_started_ == std::chrono::steady_clock::time_point{}) progress_started_ = now;
        if (progress.stage != progress_current_.stage) progress_stage_started_ = now;
        progress_current_ = progress; progress_test_files_ = uses_test_files;
        const auto& stage = progress.stage;
        std::string title = stage == "Writing" ? _("Writing the image to USB") : stage == "Verifying" ? _("Checking the written USB data") :
                            stage == "Checksum" ? _("Checking the image file") : stage == "Backing up" ? _("Saving the USB backup") :
                            stage == "Scanning" ? _("Reading the USB") : stage == "Checking source" ? _("Checking the selected image again") : stage;
        if (stage == "Synchronizing") title = uses_test_files ? _("Saving test data — still working") : progress_usb_creation_ ? _("Saving to the USB — still working") : _("Saving data — still working");
        else if (stage == "Complete" || stage == "Finishing" || stage == "Formatting complete") title = _("Finishing — please wait");
        else if (stage == "Preparing") title = _("Preparing — please wait");
        else if (uses_test_files && stage == "Writing") title = _("Writing a temporary test file");
        else if (uses_test_files && stage == "Verifying") title = _("Checking temporary test data");
        else if (uses_test_files && stage == "Checking source") title = _("Checking the temporary test image");
        if (cancel_->load()) title = stage == "Synchronizing" ? _("Stopping safely — saving buffered data") : _("Stopping safely — please wait");
        gtk_label_set_text(GTK_LABEL(progress_title_), title.c_str());

        const double part = progress.total ? std::clamp(static_cast<double>(progress.done) / static_cast<double>(progress.total), 0.0, 1.0) : 0;
        const bool creation = progress_usb_creation_ || uses_test_files;
        const bool streaming = stage == "Writing" || stage == "Verifying" || stage == "Checksum" || stage == "Backing up" || stage == "Scanning" || stage == "Checking source" || stage == "Preparing test";
        progress_indeterminate_ = !streaming || !progress.total || cancel_->load();
        int step = 0;
        if (creation) step = stage == "Checking source" ? 1 : stage == "Writing" ? 2 : stage == "Synchronizing" ? 3 : stage == "Verifying" ? 4 : (stage == "Complete" || stage == "Finishing") ? 5 : 0;
        std::string bar_text = step ? std::string(_("Step ")) + std::to_string(step) + _(" of 5") : _("Working…");
        // These are workflow milestones, not estimates of wall-clock time.
        // No active stage can fill the bar or display overall completion.
        const double fraction = step ? (static_cast<double>(step - 1) + (progress_indeterminate_ ? 0 : part)) / 5 : std::min(part, 0.95);
        gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(progress_bar_), std::min(fraction, 0.95));
        gtk_progress_bar_set_text(GTK_PROGRESS_BAR(progress_bar_), bar_text.c_str());
        update_motion();
        if (progress_indeterminate_ && animations_enabled_) gtk_progress_bar_pulse(GTK_PROGRESS_BAR(progress_bar_));
        if (!progress.detail.empty()) technical_result(progress.detail);
        refresh_progress_detail();
        if (!progress_timer_) progress_timer_ = g_timeout_add(150, +[](gpointer data) -> gboolean {
            auto* self = static_cast<Desktop*>(data);
            if (!self->alive_ || !self->busy_) { self->progress_timer_ = 0; return G_SOURCE_REMOVE; }
            if (self->progress_indeterminate_ && self->animations_enabled_) gtk_progress_bar_pulse(GTK_PROGRESS_BAR(self->progress_bar_));
            self->refresh_progress_detail();
            return G_SOURCE_CONTINUE;
        }, this);
    }
    void finish_progress(bool success) {
        release_session();
        if (progress_timer_) { g_source_remove(progress_timer_); progress_timer_ = 0; }
        progress_indeterminate_ = false;
        gtk_spinner_stop(GTK_SPINNER(progress_spinner_)); gtk_widget_set_visible(progress_spinner_, FALSE);
        const double fraction = success ? 1 : std::min(gtk_progress_bar_get_fraction(GTK_PROGRESS_BAR(progress_bar_)), 0.95);
        // Reset activity mode even if the last determinate fraction is unchanged.
        gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(progress_bar_), 0);
        gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(progress_bar_), fraction);
        gtk_progress_bar_set_text(GTK_PROGRESS_BAR(progress_bar_), success ? _("100% · Complete") : _("Stopped"));
    }
    std::string failure_advice(const std::string& error, bool changes_drive) const {
        std::string lower = error;
        std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return static_cast<char>(g_ascii_tolower(c)); });
        if (lower.find("authoriz") != std::string::npos || lower.find("permission") != std::string::npos)
            return _("Permission was not granted. Try again and approve the system authorization prompt.");
        if (lower.find("changed") != std::string::npos || lower.find("disappear") != std::string::npos || lower.find("disconnect") != std::string::npos)
            return _("The image or drive changed. Reconnect the USB and choose your image and drive again.");
        if (lower.find("space") != std::string::npos || lower.find("capacity") != std::string::npos || lower.find("larger") != std::string::npos)
            return _("There is not enough space. Choose a larger USB or free space in the backup folder.");
        if (lower.find("compressed") != std::string::npos)
            return _("This version needs an uncompressed ISO, IMG or RAW file. Extract your download first, then choose the extracted image.");
        if (lower.find("image") != std::string::npos && !changes_drive)
            return _("This image could not be used. Choose a supported ISO, IMG or RAW file from a trusted publisher. Details below explain the problem.");
        if (changes_drive) return _("The USB may contain incomplete data. Reconnect it, review the details below, and create it again before using it.");
        return _("Check that the file or USB is still connected and readable, then try again. Details below explain what happened.");
    }
    void message(const char* title, const std::string& detail) {
        auto* dialog = adw_message_dialog_new(GTK_WINDOW(window_), title, detail.c_str());
        adw_message_dialog_add_response(ADW_MESSAGE_DIALOG(dialog), "close", _("Close")); adw_message_dialog_set_close_response(ADW_MESSAGE_DIALOG(dialog), "close"); gtk_window_present(GTK_WINDOW(dialog));
    }
    using DeviceQuery = std::function<std::vector<Device>()>;
    void refresh_devices(DeviceQuery query = [] { Storage storage; return storage.devices(); }) {
        if (refreshing_ || busy_ || !alive_) return;
        refreshing_ = true;
        auto self = shared_from_this();
        // A closed window must not let process/static teardown race the
        // storage worker. Release the hold on GTK's thread after discovery,
        // including errors and results discarded because the window closed.
        g_application_hold(G_APPLICATION(app_));
        try { std::thread([self, query = std::move(query)] {
            std::vector<Device> found; std::string error;
            try { found = query(); } catch (const std::exception& e) { error = e.what(); }
            self->post([self, found = std::move(found), error] {
                self->refreshing_ = false;
                g_application_release(G_APPLICATION(self->app_));
                if (!self->alive_) return;
                // A polling response cannot change the immutable target of an operation.
                if (self->busy_) return;
                std::string discovery_report;
                if (!error.empty()) {
                    gtk_label_set_text(GTK_LABEL(self->device_status_), _("Storage service unavailable")); self->devices_.clear(); self->selected_ = GTK_INVALID_LIST_POSITION;
                    discovery_report = std::string(_("Drive discovery failed: ")) + error;
                }
                else {
                    const auto* old = self->selected_device(); const std::optional<Device> previous = old ? std::optional<Device>(*old) : std::nullopt;
                    self->all_discovered_devices_ = found;
                    self->devices_.clear(); unsigned protected_count = 0;
                    for (const auto& d : found) {
                        if (d.eligible()) self->devices_.push_back(d);
                        else { ++protected_count; discovery_report += d.path + ": " + d.safety_reason + "\n"; }
                    }
                    self->selected_ = GTK_INVALID_LIST_POSITION;
                    for (unsigned i = 0; i < self->devices_.size(); ++i)
                        if (previous && same_identity(*previous, self->devices_[i])) self->selected_ = i;
                    // Never select a different physical drive after disconnect/hotplug.
                    std::string status = std::to_string(self->devices_.size()) + _(" available · ") + std::to_string(protected_count) + _(" protected");
                    gtk_label_set_text(GTK_LABEL(self->device_status_), status.c_str());
                    discovery_report = status + "\n" + discovery_report;
                }
                if (discovery_report != self->device_report_) { self->device_report_ = discovery_report; self->record(discovery_report); }
                self->syncing_selection_ = true;
                std::vector<std::string> choices;
                for (const auto& d : self->devices_) choices.push_back(device_model_label(d) + " · " + human_size(d.size) + " · " + d.path);
                kavrune::ui::replace_device_choices(self->device_model_, _("Choose a USB drive…"), choices);
                self->sync_selection(); self->update_controls();
            });
        }).detach(); }
        catch (const std::exception& error) {
            refreshing_ = false; g_application_release(G_APPLICATION(app_));
            record(std::string(_("Could not start drive discovery: ")) + error.what());
        }
    }
    using Work = std::function<std::string(const ProgressFn&, const std::atomic_bool&)>;
    using Failure = std::function<void(const std::string&, const std::string&)>;
    void work(const char* title, Work task, std::function<void(const std::string&)> success = {}, bool cancellable = true, bool changes_drive = false, Failure failed = {}, bool uses_test_files = false, bool creates_usb = false) {
        if (busy_ || activity_saving_) return;
        busy_ = true; can_cancel_ = cancellable; cancel_ = std::make_shared<std::atomic_bool>(false);
        protect_session();
        const auto operation = ++operation_id_;
        progress_started_ = std::chrono::steady_clock::now(); progress_current_ = {}; progress_usb_creation_ = creates_usb;
        technical_result(""); apply_progress({"Preparing", 0, 0, 0, {}}, uses_test_files); report(title, _("Preparing and checking safety…")); update_controls(); record(title);
        auto self = shared_from_this(); const auto cancellation = cancel_;
        try { std::thread([self, task = std::move(task), success = std::move(success), cancellation, changes_drive, failed, uses_test_files, operation] {
            ProgressFn progress = [self, uses_test_files, operation, last = std::chrono::steady_clock::time_point{}, last_stage = std::string{}](const Progress& p) mutable {
                const auto now = std::chrono::steady_clock::now();
                if (p.stage == last_stage && now - last < std::chrono::milliseconds(120) && p.done != p.total) return;
                last = now; last_stage = p.stage;
                self->post([self, p, uses_test_files, operation] {
                    if (!self->alive_ || !self->busy_ || self->operation_id_ != operation) return;
                    self->apply_progress(p, uses_test_files);
                });
            };
            std::string result, error, image_advice; std::optional<ImageIssue> image_issue; bool stopped = false;
            try { result = task(progress, *cancellation); }
            catch (const Cancelled& e) { error = changes_drive ? e.what() : _("Operation cancelled. Your source image or drive was left unchanged."); stopped = true; }
            catch (const ImageError& e) { error = e.what(); image_issue = e.issue(); image_advice = e.advice(); }
            catch (const std::exception& e) { error = e.what(); }
            self->post([self, result, error, image_issue, image_advice, stopped, success, changes_drive, failed, operation] {
                if (!self->alive_ || self->operation_id_ != operation) return;
                self->finish_progress(error.empty());
                self->busy_ = false; self->can_cancel_ = false;
                if (error.empty()) {
                    self->report(_("Completed"), result); self->record(result);
                    try { if (success) success(result); }
                    catch (const std::exception& display_error) { self->report(_("Operation completed; display update failed"), display_error.what(), true); }
                }
                else {
                    const bool image_guidance = image_issue.has_value() && !changes_drive;
                    const std::string heading = stopped ? _("Cancelled") : image_guidance ? image_issue_heading(*image_issue) : _("Could not finish");
                    const std::string advice = stopped ? error : image_guidance ? image_advice : self->failure_advice(error, changes_drive);
                    self->report(heading, advice, !stopped && !image_guidance);
                    self->technical_result(error); self->record(std::string(stopped ? "Cancelled: " : image_guidance ? "Image guidance: " : "Failed: ") + error, stopped || image_guidance ? LogLevel::warning : LogLevel::error);
                    if (failed) failed(heading, advice);
                }
                self->update_controls(); self->refresh_devices();
                if (self->close_after_) { self->alive_ = false; gtk_window_destroy(GTK_WINDOW(self->window_)); }
            });
        }).detach(); }
        catch (const std::exception& error) {
            finish_progress(false);
            busy_ = false; can_cancel_ = false;
            const std::string heading = _("Could not start operation"), advice = _("Try the operation again. Technical details are available below.");
            report(heading, advice, true); technical_result(error.what()); if (failed) failed(heading, advice); update_controls();
        }
    }
    void choose_image(bool checksum_only = false) {
        if (busy_) return;
        auto* dialog = gtk_file_dialog_new(); gtk_file_dialog_set_title(dialog, checksum_only ? _("Choose a download to check") : _("Choose a disk image"));
        auto* filters = g_list_store_new(GTK_TYPE_FILE_FILTER); auto* filter = gtk_file_filter_new(); gtk_file_filter_set_name(filter, _("Disk images (ISO, IMG, RAW)"));
        for (const char* suffix : {"*.iso", "*.ISO", "*.img", "*.IMG", "*.raw", "*.RAW"}) gtk_file_filter_add_pattern(filter, suffix);
        g_list_store_append(filters, filter); g_object_unref(filter); filter = gtk_file_filter_new(); gtk_file_filter_set_name(filter, _("All files")); gtk_file_filter_add_pattern(filter, "*"); g_list_store_append(filters, filter);
        gtk_file_dialog_set_filters(dialog, G_LIST_MODEL(filters));
        if (checksum_only) gtk_file_dialog_set_default_filter(dialog, filter);
        g_object_unref(filter); g_object_unref(filters);
        struct ImageChoice { std::shared_ptr<Desktop> desktop; bool checksum_only; };
        gtk_file_dialog_open(dialog, GTK_WINDOW(window_), nullptr, +[](GObject* source, GAsyncResult* result, gpointer data) {
            std::unique_ptr<ImageChoice> choice(static_cast<ImageChoice*>(data)); auto self = choice->desktop; GError* error = nullptr;
            GFile* file = gtk_file_dialog_open_finish(GTK_FILE_DIALOG(source), result, &error);
            if (!self->alive_) { g_clear_object(&file); g_clear_error(&error); return; }
            if (!file) { if (error && !g_error_matches(error, GTK_DIALOG_ERROR, GTK_DIALOG_ERROR_DISMISSED)) self->message(_("Could not open image"), error->message); g_clear_error(&error); return; }
            char* path = g_file_get_path(file); g_object_unref(file);
            if (!path) { self->message(_("Local file required"), _("Download this image to a local folder first.")); return; }
            std::string chosen(path); g_free(path); self->inspect(chosen, choice->checksum_only);
        }, new ImageChoice{shared_from_this(), checksum_only}); g_object_unref(dialog);
    }
    void reset_source(const char* reason) {
        image_ = {}; digest_.clear(); source_issue_hint_.clear(); checksum_failed_ = false;
        gtk_editable_set_text(GTK_EDITABLE(expected_), "");
        gtk_drop_down_set_selected(GTK_DROP_DOWN(algorithm_), 0);
        gtk_label_set_text(GTK_LABEL(source_name_), _("No image selected")); gtk_label_set_text(GTK_LABEL(source_size_), "");
        gtk_label_set_text(GTK_LABEL(source_description_), reason); gtk_label_set_text(GTK_LABEL(image_status_), _("Choose an image"));
        gtk_widget_remove_css_class(image_status_, "success"); gtk_widget_remove_css_class(image_status_, "warning");
        gtk_label_set_text(GTK_LABEL(source_technical_), _("Image details appear after you choose a file."));
        gtk_label_set_text(GTK_LABEL(image_hash_), _("No checksum available")); gtk_label_set_text(GTK_LABEL(check_name_), _("No image selected"));
        gtk_label_set_text(GTK_LABEL(check_result_), _("Choose an image to calculate its checksum."));
        gtk_button_set_label(GTK_BUTTON(copy_hash_), _("Copy checksum"));
    }
    void source_issue(const std::string& path, const std::string& heading, const std::string& advice) {
        reset_source(advice.c_str());
        source_issue_hint_ = advice;
        gtk_label_set_text(GTK_LABEL(source_name_), base_name(path).c_str());
        gtk_label_set_text(GTK_LABEL(image_status_), heading.c_str());
        gtk_widget_add_css_class(image_status_, "warning");
        gtk_label_set_text(GTK_LABEL(source_technical_), path.c_str());
        gtk_label_set_text(GTK_LABEL(check_name_), base_name(path).c_str());
        gtk_label_set_text(GTK_LABEL(check_result_), advice.c_str());
    }
    void inspect(const std::string& path, bool checksum_only = false) {
        if (busy_) return;
        reset_source(_("Checking the file before use…")); update_controls(); gtk_label_set_text(GTK_LABEL(source_name_), base_name(path).c_str());
        gtk_label_set_text(GTK_LABEL(image_status_), _("Checking image…"));
        gtk_label_set_text(GTK_LABEL(source_size_), ""); gtk_label_set_text(GTK_LABEL(check_name_), base_name(path).c_str());
        gtk_label_set_text(GTK_LABEL(check_result_), _("Calculating SHA-256…"));
        gtk_label_set_text(GTK_LABEL(source_description_), _("Inspecting image contents…")); gtk_label_set_text(GTK_LABEL(image_hash_), _("Calculating SHA-256…"));
        auto inspected = std::make_shared<Image>(); auto digest = std::make_shared<std::string>();
        work(checksum_only ? _("Checking downloaded file") : _("Inspecting source image"), [path, inspected, digest, checksum_only](const ProgressFn& progress, const std::atomic_bool& cancel) {
            try { *inspected = inspect_image(path); }
            catch (const ImageError& error) {
                if (!checksum_only || error.issue() == ImageIssue::incomplete) throw;
                *inspected = identify_file(path);
                inspected->kind = "Checksum-only file"; inspected->description = error.advice();
                inspected->raw_writable = false;
            }
            *digest = checksum(path, "sha256", progress, cancel);
            const auto checked = identify_file(path);
            if (!same_source(*inspected, checked))
                throw Error(_("The image changed while it was being checked. Choose it again."));
            inspected->expected_sha256 = *digest;
            return std::string(_("Image inspected. SHA-256 checksum calculated."));
        }, [this, inspected, digest](const std::string&) {
            image_ = *inspected; digest_ = *digest; digest_algorithm_ = "sha256";
            gtk_label_set_text(GTK_LABEL(source_name_), image_.name.c_str());
            std::string explanation;
            if (image_.kind.find("Windows") != std::string::npos) explanation = _("Windows installers need a different USB creation method. Windows support is not available in this version.");
            else if (image_.kind == "Checksum-only file") explanation = image_.description + " " + _("This file is available for checksum checks only. Choose a complete USB-ready image to create a USB.");
            else if (!image_.raw_writable) explanation = image_.description + " " + _("You can still use Check download to compare its checksum with the publisher's.");
            else if (!image_.bootable) explanation = _("This disk image can be copied, but Kavrune could not confirm boot information. Use a trusted image intended for USB drives.");
            else explanation = _("This image can be written to a USB. Its existing boot information will be kept.");
            gtk_label_set_text(GTK_LABEL(source_description_), explanation.c_str());
            gtk_label_set_text(GTK_LABEL(source_size_), human_size(image_.size).c_str());
            gtk_label_set_text(GTK_LABEL(image_status_), image_.raw_writable ? (image_.bootable ? _("Ready to write") : _("Check image source")) : image_.kind == "Checksum-only file" ? _("Checksum only") : _("Different creation method needed"));
            gtk_widget_add_css_class(image_status_, image_.raw_writable && image_.bootable ? "success" : "warning");
            gtk_label_set_text(GTK_LABEL(source_technical_), (image_.kind + "\n" + image_.description + "\n" + image_.path).c_str());
            gtk_label_set_text(GTK_LABEL(check_name_), (image_.name + "\n" + human_size(image_.size)).c_str()); gtk_label_set_text(GTK_LABEL(image_hash_), digest_.c_str());
            gtk_label_set_text(GTK_LABEL(check_result_), (std::string("SHA-256\n") + digest_).c_str());
            gtk_button_set_label(GTK_BUTTON(copy_hash_), _("Copy SHA-256"));
            report(image_.kind == "Checksum-only file" ? _("File ready for checksum comparison") : _("Image checked"), explanation);
            technical_result(image_.description);
            update_controls();
        }, true, false, [this, path](const std::string& heading, const std::string& advice) { source_issue(path, heading, advice); });
    }
    void calculate_checksum() {
        if (image_.path.empty()) return;
        const Image source = image_; const std::string algo = gtk_drop_down_get_selected(GTK_DROP_DOWN(algorithm_)) == 1 ? "sha512" : "sha256";
        std::string expected = gtk_editable_get_text(GTK_EDITABLE(expected_));
        expected.erase(std::remove_if(expected.begin(), expected.end(), [](unsigned char c) { return g_ascii_isspace(c); }), expected.end());
        std::transform(expected.begin(), expected.end(), expected.begin(), [](unsigned char c) { return static_cast<char>(g_ascii_tolower(c)); });
        const size_t length = algo == "sha256" ? 64 : 128;
        if (!expected.empty() && (expected.size() != length || expected.find_first_not_of("0123456789abcdef") != std::string::npos)) {
            message(_("Check the expected checksum"), _("Paste only the hexadecimal checksum for the selected algorithm.")); return;
        }
        work(_("Calculating image checksum"), [source, algo](const ProgressFn& progress, const std::atomic_bool& cancel) {
                if (!same_source(source, identify_file(source.path))) throw Error(_("The file changed after selection. Choose it again."));
                const auto result = checksum(source.path, algo, progress, cancel);
                if (!same_source(source, identify_file(source.path))) throw Error(_("The file changed while checking. Choose it again."));
                return result;
            },
            [this, expected, algo](const std::string& result) {
                digest_ = result; digest_algorithm_ = algo;
                gtk_label_set_text(GTK_LABEL(check_result_), ((algo == "sha512" ? std::string("SHA-512\n") : std::string("SHA-256\n")) + result).c_str());
                gtk_button_set_label(GTK_BUTTON(copy_hash_), algo == "sha512" ? _("Copy SHA-512") : _("Copy SHA-256"));
                if (expected.empty()) report(_("Checksum calculated"), _("Compare this checksum with one published by the image publisher."));
                else if (expected == result) { checksum_failed_ = false; report(_("Checksum matches"), image_.raw_writable ? _("The image matches the publisher's checksum. You can continue creating your USB.") : image_.kind == "Checksum-only file" ? _("The file matches the publisher's checksum. Checksum verification does not make this file suitable for creating a USB.") : _("The file matches the publisher's checksum. It still needs the creation method explained in step 1.")); record(_("Expected checksum matched.")); }
                else { checksum_failed_ = true; report(_("Checksum does not match"), _("Creating a USB is blocked. Check that you pasted the correct checksum, or download the image again and choose it again."), true); record(_("Expected checksum did not match.")); }
                update_controls();
            }, true, false, [this, source](const std::string& heading, const std::string& advice) { source_issue(source.path, heading, advice); });
    }
    GtkWidget* build_confirm_dialog(const char* action, const Device& device, bool destructive, const std::string& plan, Fn execute) {
        const std::string model = device_model_label(device);
        const std::string port = !device.usb_port.empty() ? device.usb_port :
            (device.connection.empty() ? std::string(_("External storage")) : device.connection);
        std::ostringstream details;
        details << _("USB model: ") << model << '\n'
                << _("Capacity: ") << human_size(device.size) << " (" << format_exact_bytes(device.size) << ")\n"
                << _("Physical USB port: ") << port << '\n'
                << _("Device path: ") << device.path << '\n'
                << _("Serial: ") << (device.serial_missing ? _("not reported (pinned by USB port, VID:PID, and size)") : device.serial);
        if (!device.usb_vid.empty() && !device.usb_pid.empty())
            details << "  ·  VID:PID " << device.usb_vid << ':' << device.usb_pid;
        if (!device.mount_points.empty())
            details << '\n' << device.mount_points.size() << _(" mounted volume(s); they will be unmounted.");
        details << "\n\n" << plan;
        if (destructive) details << "\n\n" << _("All existing files and partitions on this drive will be lost. This operation is not a secure full-drive erase.");
        else details << "\n\n" << _("Mounted volumes will be unmounted. This operation reads the drive without changing its contents.");
        auto* dialog = adw_message_dialog_new(GTK_WINDOW(window_), action, details.str().c_str());
        gtk_window_set_modal(GTK_WINDOW(dialog), TRUE);
        adw_message_dialog_add_response(ADW_MESSAGE_DIALOG(dialog), "cancel", _("Cancel"));
        const std::string proceed_label = destructive
            ? (std::string(action) + " — " + model + " (" + human_size(device.size) + ")")
            : std::string(action);
        adw_message_dialog_add_response(ADW_MESSAGE_DIALOG(dialog), "proceed", proceed_label.c_str());
        adw_message_dialog_set_default_response(ADW_MESSAGE_DIALOG(dialog), "cancel");
        adw_message_dialog_set_close_response(ADW_MESSAGE_DIALOG(dialog), "cancel");
        if (destructive) {
            adw_message_dialog_set_response_appearance(ADW_MESSAGE_DIALOG(dialog), "proceed", ADW_RESPONSE_DESTRUCTIVE);
            adw_message_dialog_set_response_enabled(ADW_MESSAGE_DIALOG(dialog), "proceed", FALSE);
            auto* extra = box(GTK_ORIENTATION_VERTICAL, 8);
            if (device.serial_missing) {
                append(extra, note(_("This device reports no hardware serial number. It is pinned by physical USB port, VID:PID, and exact capacity."), true));
            }
            const std::string required = base_name(device.path);
            append(extra, label(std::string(_("Type the drive name to confirm: ")) + required, "card-caption"));
            auto* entry = gtk_entry_new();
            gtk_entry_set_placeholder_text(GTK_ENTRY(entry), required.c_str());
            append(extra, entry);
            adw_message_dialog_set_extra_child(ADW_MESSAGE_DIALOG(dialog), extra);
            struct ConfirmEntry { AdwMessageDialog* dialog; std::string required; };
            g_signal_connect_data(entry, "changed", G_CALLBACK(+[](GtkEditable* e, gpointer data) {
                auto* c = static_cast<ConfirmEntry*>(data); adw_message_dialog_set_response_enabled(c->dialog, "proceed", c->required == gtk_editable_get_text(e));
            }), new ConfirmEntry{ADW_MESSAGE_DIALOG(dialog), required}, +[](gpointer p, GClosure*) { delete static_cast<ConfirmEntry*>(p); }, G_CONNECT_DEFAULT);
        }
        auto self = shared_from_this();
        auto* callback = new Fn([self, execute = std::move(execute)] { if (self->alive_ && !self->busy_) execute(); });
        g_signal_connect_data(dialog, "response", G_CALLBACK(+[](AdwMessageDialog*, const char* response, gpointer data) {
            if (std::string(response) == "proceed") (*static_cast<Fn*>(data))();
        }), callback, +[](gpointer p, GClosure*) { delete static_cast<Fn*>(p); }, G_CONNECT_DEFAULT);
        return dialog;
    }
    void confirm_device(const char* action, const Device& device, bool destructive, const std::string& plan, Fn execute) {
        gtk_window_present(GTK_WINDOW(build_confirm_dialog(action, device, destructive, plan, std::move(execute))));
    }
    void create_media() {
        const auto* selected = selected_device(); if (busy_ || !selected || !selected->eligible() || !image_.raw_writable || !image_.size || image_.size > selected->size || checksum_failed_) return;
        const Device target = *selected; const Image source = image_;
        const std::string plan = std::string(_("Source: ")) + source.name + " (" + human_size(source.size) + ")\n" +
            _("Plan: unmount volumes, clear leading/trailing partition headers, write the original image layout, flush all data, verify every written byte, and refresh the drive.");
        confirm_device(_("Erase USB and create"), target, true, plan, [this, target, source] {
            if (checksum_failed_) return;
            work(_("Creating your USB"), [target, source](const ProgressFn& progress, const std::atomic_bool& cancel) {
                Storage storage(&cancel); const auto checked = storage.revalidate(target);
                const Image current_source = inspect_image(source.path);
                if (!same_source(source, current_source))
                    throw Error(_("The source image changed after selection. Choose it again before creating media."));
                if (storage.source_on_device(source.path, checked)) throw Error(_("The source image is stored on the target drive. Move it to another drive first."));
                if (cancel) throw Cancelled();
                storage.unmount(checked); const auto current = storage.revalidate(checked);
                std::string hash;
                {
                    const auto fds = storage.open_for_restore(current);
                    UniqueFd write_fd(fds.write_fd);
                    UniqueFd read_fd(fds.read_fd);
                    hash = write_image(source, write_fd.fd, current.size, true, progress, cancel, read_fd.fd);
                }
                progress({"Finishing", 0, 0, 0, "Refreshing the USB after verified data has been synchronized."});
                storage.rescan(current); return hash;
            }, [this](const std::string& hash) {
                report(_("Written and verified"), _("Every written byte matches your image. Safely eject the USB in your file manager. To boot from it, restart the computer and choose USB in its boot menu. The key and supported images depend on your computer."));
                technical_result(_("Written image SHA-256: ") + hash);
                record(_("USB written and verified. SHA-256: ") + hash);
            }, true, true, {}, false, true);
        });
    }
    void format_drive() {
        const auto* selected = selected_device(); if (busy_ || !selected) return; const Device target = *selected;
        const auto options = format_options();
        try { validate_format_options(options, target.size); }
        catch (const Error& error) { message(_("Check the USB settings"), error.what()); return; }
        const std::string plan = std::string(_("Create a new ")) + (options.scheme == "gpt" ? "GPT" : "MBR") + _(" partition table with one ") +
            (options.filesystem == "vfat" ? "FAT32" : options.filesystem == "exfat" ? "exFAT" : "ext4") + _(" volume. Label: ") + options.label;
        confirm_device(_("Erase and format drive"), target, true, plan, [this, target, options] {
            work(_("Formatting drive"), [target, options](const ProgressFn& progress, const std::atomic_bool& cancel) {
                Storage storage(&cancel); storage.format(target, options, progress, cancel); return std::string(_("Drive formatted successfully. It is ready for files."));
            }, [this](const std::string& result) { report(_("USB ready for files"), result + " " + _("Open the USB in your file manager to copy files onto it.")); }, false, true);
        });
    }
    void backup_drive() {
        const auto* selected = selected_device(); if (busy_ || !selected) return; const Device target = *selected;
        auto* dialog = gtk_file_dialog_new(); gtk_file_dialog_set_title(dialog, _("Save a full drive backup")); gtk_file_dialog_set_initial_name(dialog, (base_name(target.path) + "-backup.img").c_str());
        struct SaveContext { std::shared_ptr<Desktop> self; Device target; };
        gtk_file_dialog_save(dialog, GTK_WINDOW(window_), nullptr, +[](GObject* source, GAsyncResult* result, gpointer data) {
            std::unique_ptr<SaveContext> ctx(static_cast<SaveContext*>(data)); GError* error = nullptr; GFile* file = gtk_file_dialog_save_finish(GTK_FILE_DIALOG(source), result, &error);
            if (!ctx->self->alive_) { g_clear_object(&file); g_clear_error(&error); return; }
            if (!file) { if (error && !g_error_matches(error, GTK_DIALOG_ERROR, GTK_DIALOG_ERROR_DISMISSED)) ctx->self->message(_("Could not choose backup location"), error->message); g_clear_error(&error); return; }
            char* p = g_file_get_path(file); g_object_unref(file); if (!p) { ctx->self->message(_("Local folder required"), _("Choose a local folder for this backup.")); return; }
            std::string destination(p); g_free(p); const Device target = ctx->target; auto self = ctx->self;
            std::error_code exists_error;
            if (std::filesystem::exists(destination, exists_error)) {
                self->message(_("Choose a new backup filename"), _("A file already exists there. Kavrune preserves existing files. Choose another filename or folder for this backup.")); return;
            }
            if (exists_error) { self->message(_("Check the backup folder"), exists_error.message()); return; }
            self->confirm_device(_("Back up drive"), target, false, std::string(_("Save the whole drive (") ) + human_size(target.size) + _(") to:\n") + destination + _("\nExisting files will never be overwritten."), [self, target, destination] {
                self->work(_("Backing up drive"), [target, destination](const ProgressFn& progress, const std::atomic_bool& cancel) {
                    Storage storage(&cancel); const auto checked = storage.revalidate(target);
                    const std::string parent = std::filesystem::path(destination).parent_path().string();
                    if (storage.source_on_device(parent, checked)) throw Error(_("The backup cannot be saved onto the drive being backed up."));
                    std::error_code space_error;
                    const auto space = std::filesystem::space(parent, space_error);
                    if (!space_error && space.available < checked.size)
                        throw Error(_("There is not enough free space in the backup folder for the whole USB. Choose a folder on a drive with more free space."));
                    if (cancel) throw Cancelled();
                    storage.unmount(checked); const auto current = storage.revalidate(checked); UniqueFd fd(storage.open_device(current, false));
                    const auto hash = backup_image(fd.fd, current.size, destination, progress, cancel);
                    return hash;
                }, [self, destination](const std::string& hash) {
                    self->report(_("Backup saved"), _("Your full USB backup is saved. To use the USB's files again, open it in your file manager; its volumes were unmounted while backing up."));
                    self->technical_result(destination + "\nSHA-256: " + hash);
                });
            });
        }, new SaveContext{shared_from_this(), target}); g_object_unref(dialog);
    }
    void scan_drive() {
        const auto* selected = selected_device(); if (busy_ || !selected) return; const Device target = *selected;
        confirm_device(_("Scan drive"), target, false, _("Read every byte to check for unreadable areas. This scan cannot prove genuine capacity or predict future drive failure."), [this, target] {
            work(_("Scanning drive"), [target](const ProgressFn& progress, const std::atomic_bool& cancel) {
                Storage storage(&cancel); const auto checked = storage.revalidate(target); if (cancel) throw Cancelled(); storage.unmount(checked);
                const auto current = storage.revalidate(checked); UniqueFd fd(storage.open_device(current, false)); read_scan(fd.fd, current.size, progress, cancel);
                return std::string(_("No unreadable bytes were found. This does not test genuine capacity or writing. To use the USB's files again, open it in your file manager; its volumes were unmounted during the check."));
            }, [this](const std::string& result) { report(_("USB read check passed"), result); });
        });
    }
    void safe_test() {
        if (busy_) return;
        auto result_out = std::make_shared<SelfTestResult>();
        work(_("Running a safe test"), [result_out](const ProgressFn& progress, const std::atomic_bool& cancel) {
            *result_out = run_self_test(progress, cancel);
            return human_size(result_out->bytes) + "\nSHA-256: " + result_out->sha256;
        }, [this, result_out](const std::string& result) {
            last_self_test_ = *result_out;
            report(_("Safe test passed"), _("Writing and verification work with temporary files. No USB was changed. An actual USB and your computer's boot firmware still need testing."));
            technical_result(result + _("\nTemporary test files were removed. No physical drive was opened."));
            record(_("Safe test passed; no USB was changed."));
        }, true, false, {}, true);
    }
    std::string diagnostics_json() const {
        std::string saved_diagnostics;
        try { saved_diagnostics = read_diagnostics(); }
        catch (const std::exception&) {
            auto* buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(activity_view_));
            GtkTextIter start, end;
            gtk_text_buffer_get_bounds(buffer, &start, &end);
            gchar* text = gtk_text_buffer_get_text(buffer, &start, &end, FALSE);
            saved_diagnostics = text ? text : "";
            g_free(text);
        }
        std::ostringstream out;
        out << "{\"application\":\"Kavrune\",\"version\":" << json_escape(KAVRUNE_VERSION)
            << ",\"image\":" << (image_.path.empty() ? "null" : image_json(image_))
            << ",\"self_test\":" << (last_self_test_ ? self_test_json(*last_self_test_) : "null")
            << ",\"devices\":[";
        const auto& listed = !all_discovered_devices_.empty() ? all_discovered_devices_ : devices_;
        for (size_t i = 0; i < listed.size(); ++i) {
            if (i > 0) out << ',';
            out << device_json(listed[i]);
        }
        out << "],\"device_report\":" << json_escape(device_report_)
            << ",\"diagnostics\":" << json_escape(saved_diagnostics) << '}';
        return out.str();
    }
    void copy_structured_diagnostics() {
        const auto payload = diagnostics_json();
        gdk_clipboard_set_text(gtk_widget_get_clipboard(window_), payload.c_str());
        gtk_label_set_text(GTK_LABEL(activity_status_), _("Structured diagnostics JSON copied to the clipboard. Review it for local paths, device IDs, or serials before sharing."));
        gtk_button_set_label(GTK_BUTTON(copy_diagnostics_), _("Diagnostics copied"));
        if (copy_feedback_timer_) g_source_remove(copy_feedback_timer_);
        copy_feedback_timer_ = g_timeout_add(2500, +[](gpointer data) -> gboolean {
            auto* self = static_cast<Desktop*>(data);
            self->copy_feedback_timer_ = 0;
            if (self->alive_ && self->copy_diagnostics_) gtk_button_set_label(GTK_BUTTON(self->copy_diagnostics_), _("Copy Diagnostics"));
            return G_SOURCE_REMOVE;
        }, this);
    }
    void build_help() {
        auto* v = page("help"); append(v, hero(_("START HERE"), _("How to use Kavrune"), _("Make a USB in three steps. You do not need to know partition tables or filesystems to create one.")));
        GtkWidget* contents;
        append(v, card("✓", _("Try a safe test first"), _("Check writing and verification using temporary files on your computer. No USB is needed or changed."), &contents));
        auto* test = control(button(_("Try a safe test"), "suggested-action")); gtk_widget_set_halign(test, GTK_ALIGN_START); click(test, [this] { safe_test(); }); append(contents, test);
        append(contents, label(_("A passing safe test checks the software's file-writing path. It cannot confirm a physical USB or guarantee a computer will boot."), "card-caption"));
        append(v, card("1", _("Download and choose an image"), _("An ISO or IMG is a file containing an operating system, such as a Linux distribution."), &contents));
        append(contents, label(_("Get a USB-ready image from the operating system's official website. In Create USB, choose that downloaded file. Kavrune checks the file before allowing you to continue. To check the download against the publisher's fingerprint, use Check download and paste their checksum."), "card-caption"));
        append(v, card("2", _("Connect a USB and keep a backup"), _("Everything on the selected USB will be erased during creation."), &contents));
        append(contents, label(_("Copy files you need to another drive first, or use Back up USB to save a complete image. Select your USB by its name and capacity. Kavrune does not select it automatically. Do not use a drive that holds your only copy of important files."), "card-caption"));
        append(v, card("3", _("Create, wait, and boot"), _("Choose Create USB, confirm the exact drive, then keep it connected."), &contents));
        append(contents, label(_("First Kavrune writes the image. Then it reads the written data back and checks every byte. Wait for Written and verified. Safely eject the USB in your file manager, then restart the computer and choose the USB in its boot menu. The menu key and supported images depend on the computer; check its manufacturer's instructions."), "card-caption"));
        append(v, card("?", _("Create USB or Format USB?"), nullptr, &contents));
        append(contents, label(_("Create USB copies a system image, including its own boot layout. Use it to try or install Linux, or to restore a disk backup. Format USB erases the drive and makes it ready for normal files. Formatting alone does not make an operating system USB."), "card-caption"));
        append(v, card("?", _("Why is my USB missing?"), nullptr, &contents));
        append(contents, label(_("Reconnect it and choose Refresh. Kavrune hides internal, in-use, read-only and other protected drives. Some adapters or drives do not provide the identity information needed for safe writing. Activity lists the protection reason. If the storage service is unavailable, check that UDisks2 is running."), "card-caption"));
        append(v, card("i", _("What this preview supports"), nullptr, &contents));
        append(contents, label(_("USB-ready Linux images and raw disk backups, full verification, formatting, backups, image checksums and read scans. Windows installer creation, persistent Linux storage, compressed images, fake-capacity tests and automatic image downloads are not available. Physical drive and boot testing, accessibility review and enterprise security qualification remain pending."), "card-caption"));
        append(v, note(_("Preview software, supplied without warranty. Storage operations can cause data loss. Keep backups and check the selected drive before confirming an erase."), true));
        append(v, card("i", _("Legal, privacy & support"), _("Read the terms, privacy notice, disclaimer, open-source license, dependency notices and support guide. These documents are included in the app and work offline."), &contents));
        legal_access_ = button(_("Read legal & privacy"), "secondary-button"); gtk_widget_set_halign(legal_access_, GTK_ALIGN_START);
        click(legal_access_, [this] { gtk_window_present(GTK_WINDOW(LegalViewer::create(GTK_WINDOW(window_)))); }); append(contents, legal_access_);
    }
    void build_create() {
        auto* v = page("create"); append(v, hero(_("USB CREATION"), _("Create your bootable USB"), _("Put a Linux system image on a USB so you can try or install it on a computer.")));
        auto* preparation = box(GTK_ORIENTATION_VERTICAL, 8); gtk_widget_add_css_class(preparation, "safety-note");
        append(preparation, label(_("Before you start"), "card-title"));
        append(preparation, label(_("1. Download a complete USB-ready Linux ISO to your computer.\n2. Copy any files you need from the USB to another drive. This USB will be erased.\n3. Choose the image and your USB below. You do not need to format it first."), "card-caption"));
        auto* boot_help = gtk_expander_new(_("How to start the computer from this USB"));
        gtk_expander_set_child(GTK_EXPANDER(boot_help), label(_("After Written and verified appears: safely eject the USB, reconnect it to the computer you want to start, restart that computer, and select the USB in its boot menu. The boot-menu key depends on the computer; check its manufacturer's instructions. Reaching the Linux installer or live system is enough for a boot test. Start installation only when you intend to change that computer's disks."), "card-caption"));
        append(preparation, boot_help); append(v, preparation);
        auto* intro = box(GTK_ORIENTATION_HORIZONTAL, 12); auto* intro_text = label(_("First time? Test Kavrune safely without a USB."), "card-caption"); gtk_widget_set_hexpand(intro_text, TRUE); append(intro, intro_text);
        auto* test = control(button(_("Try a safe test"), "secondary-button")); click(test, [this] { safe_test(); }); append(intro, test); append(v, intro);
        GtkWidget* contents; append(v, card("1", _("Choose your system image"), _("Download an ISO or IMG from your operating system's official website, then choose the file here."), &contents));
        auto* row = box(GTK_ORIENTATION_HORIZONTAL, 14); auto* icon = gtk_image_new_from_icon_name("application-x-cd-image-symbolic"); gtk_image_set_pixel_size(GTK_IMAGE(icon), 25); gtk_widget_add_css_class(icon, "source-icon"); gtk_widget_set_valign(icon, GTK_ALIGN_START); append(row, icon);
        auto* info = box(GTK_ORIENTATION_VERTICAL, 5); gtk_widget_set_hexpand(info, TRUE); source_name_ = label(_("Choose an operating system image"), "file-name");
        source_description_ = label(_("An image file contains the system you want to put on your USB."), "card-caption"); source_size_ = label("", "card-caption");
        gtk_label_set_selectable(GTK_LABEL(source_name_), TRUE); append(info, source_name_); append(info, source_description_); append(info, source_size_); append(row, info);
        append(contents, row);
        auto* source_actions = box(GTK_ORIENTATION_HORIZONTAL, 12); auto* choose = control(button(_("Choose image…"), "secondary-button")); click(choose, [this] { choose_image(); }); append(source_actions, choose);
        image_status_ = label(_("Choose an image"), "status-badge"); gtk_widget_set_hexpand(image_status_, TRUE); append(source_actions, image_status_); append(contents, source_actions);
        auto* expander = gtk_expander_new(_("Image details and checksum")); auto* details = box(GTK_ORIENTATION_VERTICAL, 8);
        source_technical_ = label(_("Image details appear after you choose a file."), "technical-text"); gtk_label_set_selectable(GTK_LABEL(source_technical_), TRUE); append(details, source_technical_);
        append(details, label("SHA-256", "card-caption")); image_hash_ = label(_("Calculated automatically after selection"), "checksum");
        gtk_label_set_selectable(GTK_LABEL(image_hash_), TRUE); gtk_label_set_wrap_mode(GTK_LABEL(image_hash_), PANGO_WRAP_CHAR); append(details, image_hash_); gtk_expander_set_child(GTK_EXPANDER(expander), details); append(contents, expander);
        append(v, target_card());
        append(v, card("3", _("Review and create"), _("Creating this USB erases everything currently on it."), &contents));
        review_text_ = label(_("Your image and USB will appear here when both are selected."), "review-summary"); append(contents, review_text_);
        append(contents, note(_("Kavrune checks every written byte before reporting success. Keep the USB connected until both writing and checking finish.")));
        create_hint_ = label(_("Next: choose your operating system image in step 1."), "next-step"); append(contents, create_hint_);
        create_ = button(_("Create USB…"), "suggested-action"); gtk_widget_add_css_class(create_, "action-button"); gtk_widget_set_halign(create_, GTK_ALIGN_END); click(create_, [this] { create_media(); }); append(contents, create_);
    }
    void build_format() {
        auto* v = page("format"); append(v, hero(_("EVERYDAY FILES"), _("Use your USB for files"), _("Erase the USB and make space for photos, documents and other files. This does not install an operating system."))); append(v, target_card("1"));
        GtkWidget* contents; append(v, card("2", _("Set up your USB"), _("Keep the defaults for everyday files. Use exFAT if you need files larger than 4 GB."), &contents));
        auto field = [this](GtkWidget* parent, const char* text, GtkWidget* w) { auto* row = box(GTK_ORIENTATION_VERTICAL, 6); auto* title = field_label(text, w); persistent_labels_.push_back(title); append(row, title); gtk_widget_set_hexpand(w, TRUE); append(row, control(w)); append(parent, row); };
        const char* filesystems[] = {"FAT32 · everyday files, widely compatible", "exFAT · files larger than 4 GB", "ext4 · Linux computers only", nullptr}; filesystem_ = gtk_drop_down_new_from_strings(filesystems); field(contents, _("What will you use it for?"), filesystem_);
        volume_label_ = gtk_entry_new(); gtk_editable_set_text(GTK_EDITABLE(volume_label_), "KAVRUNE"); gtk_entry_set_max_length(GTK_ENTRY(volume_label_), 16); field(contents, _("USB name"), volume_label_);
        append(contents, label(_("Use letters, numbers, spaces, underscores or hyphens. FAT32 names allow 11 characters, exFAT 15, and ext4 16."), "card-caption"));
        auto* advanced = gtk_expander_new(_("Advanced settings")); auto* advanced_contents = box(GTK_ORIENTATION_VERTICAL, 8);
        const char* schemes[] = {"GPT · modern computers (default)", "MBR · older devices", nullptr}; scheme_ = gtk_drop_down_new_from_strings(schemes); field(advanced_contents, _("Partition table"), scheme_);
        gtk_expander_set_child(GTK_EXPANDER(advanced), advanced_contents); append(contents, advanced);
        append(v, note(_("Formatting removes files and partitions. FAT32 limits individual files to 4 GiB. exFAT works well for larger files; ext4 is intended for Linux."), true));
        format_ = button(_("Format drive"), "destructive-action"); gtk_widget_add_css_class(format_, "action-button"); click(format_, [this] { format_drive(); });
        append(v, action_row(format_, _("Formatting cannot be cancelled once it starts.")));
        format_hint_ = label("", "next-step"); append(v, format_hint_);
        for (auto* setting : {filesystem_, scheme_}) g_signal_connect(setting, "notify::selected", G_CALLBACK(+[](GObject*, GParamSpec*, gpointer data) { static_cast<Desktop*>(data)->update_controls(); }), this);
        g_signal_connect(volume_label_, "changed", G_CALLBACK(+[](GtkEditable*, gpointer data) { static_cast<Desktop*>(data)->update_controls(); }), this);
    }
    void build_backup() {
        auto* v = page("backup"); append(v, hero(_("KEEP YOUR DATA"), _("Back up your USB"), _("Save a complete copy of your USB in one file before you erase or change it."))); append(v, target_card("1"));
        GtkWidget* contents; append(v, card("2", _("Choose where to save"), _("The backup is an uncompressed IMG file, the size of the whole drive."), &contents));
        append(contents, label(_("Choose a destination on a different drive with enough free space. Existing files are protected against overwrite. A cancelled backup is removed automatically."), "card-caption"));
        append(v, note(_("The source is opened read-only. Mounted volumes are unmounted to keep the backup consistent. Restore a backup later using Create USB.")));
        backup_ = button(_("Save backup…"), "suggested-action"); gtk_widget_add_css_class(backup_, "action-button"); click(backup_, [this] { backup_drive(); }); append(v, action_row(backup_, _("Your source drive contents are preserved.")));
    }
    void build_check() {
        auto* v = page("check"); append(v, hero(_("CHECK YOUR DOWNLOAD"), _("Is your image file complete?"), _("A checksum is a file's fingerprint. Compare it with the one on the publisher's website to check your download.")));
        GtkWidget* contents; append(v, card("1", _("Select your image"), _("Checksums validate file integrity. Use a trusted publisher's checksum."), &contents));
        auto* row = box(GTK_ORIENTATION_HORIZONTAL, 16); check_name_ = label(_("No image selected"), "file-name"); gtk_widget_set_hexpand(check_name_, TRUE); append(row, check_name_);
        auto* choose = control(button(_("Choose image…"), "secondary-button")); click(choose, [this] { choose_image(true); }); append(row, choose); append(contents, row);
        append(v, card("2", _("Compare a checksum"), _("Expected value is optional. Paste the hexadecimal value only."), &contents));
        const char* algorithms[] = {"SHA-256", "SHA-512", nullptr}; algorithm_ = control(gtk_drop_down_new_from_strings(algorithms));
        auto* algorithm_label = field_label(_("Checksum _algorithm"), algorithm_); persistent_labels_.push_back(algorithm_label); append(contents, algorithm_label); append(contents, algorithm_);
        expected_ = control(gtk_entry_new());
        auto* expected_label = field_label(_("_Expected checksum (optional)"), expected_); persistent_labels_.push_back(expected_label); append(contents, expected_label);
        gtk_entry_set_placeholder_text(GTK_ENTRY(expected_), _("Paste the publisher's hexadecimal checksum")); gtk_entry_set_max_length(GTK_ENTRY(expected_), 256); gtk_widget_set_tooltip_text(expected_, _("Expected hexadecimal checksum")); append(contents, expected_);
        check_result_ = label(_("The calculated checksum will appear here."), "checksum"); gtk_label_set_selectable(GTK_LABEL(check_result_), TRUE); gtk_label_set_wrap_mode(GTK_LABEL(check_result_), PANGO_WRAP_CHAR); append(contents, check_result_);
        copy_hash_ = button(_("Copy checksum"), "secondary-button"); click(copy_hash_, [this] { if (!digest_.empty()) gdk_clipboard_set_text(gtk_widget_get_clipboard(window_), digest_.c_str()); }); gtk_widget_set_halign(copy_hash_, GTK_ALIGN_START); append(contents, copy_hash_);
        check_ = button(_("Calculate and compare"), "suggested-action"); gtk_widget_add_css_class(check_, "action-button"); click(check_, [this] { calculate_checksum(); }); append(v, action_row(check_, _("Reads only the selected image file.")));
    }
    void build_scan() {
        auto* v = page("scan"); append(v, hero(_("CHECK YOUR USB"), _("Check for reading problems"), _("Read the USB to find data that cannot be read. Your files are kept."))); append(v, target_card("1"));
        GtkWidget* contents; append(v, card("2", _("Full read scan"), _("Every address reported by the drive is read once."), &contents));
        append(contents, label(_("This may take hours on a large drive. A successful scan means its contents were readable during this operation. It does not detect fake capacity, test write reliability, or predict future failures."), "card-caption"));
        append(v, note(_("The drive is opened read-only. Its volumes are unmounted before scanning. You can cancel the scan at any time.")));
        scan_ = button(_("Scan drive"), "suggested-action"); gtk_widget_add_css_class(scan_, "action-button"); click(scan_, [this] { scan_drive(); }); append(v, action_row(scan_, _("No data is written by this scan.")));
    }
    void about() {
        auto* dialog = adw_about_window_new(); adw_about_window_set_application_name(ADW_ABOUT_WINDOW(dialog), "Kavrune");
        adw_about_window_set_application_icon(ADW_ABOUT_WINDOW(dialog), "org.kavrune.Kavrune"); adw_about_window_set_version(ADW_ABOUT_WINDOW(dialog), KAVRUNE_VERSION);
        adw_about_window_set_developer_name(ADW_ABOUT_WINDOW(dialog), _("Kavrune contributors")); adw_about_window_set_license_type(ADW_ABOUT_WINDOW(dialog), GTK_LICENSE_MIT_X11);
        adw_about_window_set_copyright(ADW_ABOUT_WINDOW(dialog), _("Copyright © 2026 Kavrune contributors"));
        adw_about_window_set_comments(ADW_ABOUT_WINDOW(dialog), _("An independent Linux-native media utility.\n\nPreview scope: raw hybrid images, mandatory readback verification, formatting, drive backup, checksums, and read-only scans.\n\nWindows installer creation, persistence, compressed images, fake-capacity testing and boot certification are not implemented in this preview. Hardware qualification and security review are required before enterprise deployment.\n\nOriginal project source and artwork are MIT licensed. Dependencies retain their respective licenses."));
        adw_about_window_add_link(ADW_ABOUT_WINDOW(dialog), _("Legal, privacy, notices and support"), "kavrune:legal");
        g_signal_connect(dialog, "activate-link", G_CALLBACK(+[](AdwAboutWindow* parent, const char* uri, gpointer) -> gboolean {
            if (std::string(uri) != "kavrune:legal") return FALSE;
            gtk_window_present(GTK_WINDOW(LegalViewer::create(GTK_WINDOW(parent)))); return TRUE;
        }), nullptr);
        gtk_window_set_transient_for(GTK_WINDOW(dialog), GTK_WINDOW(window_)); gtk_window_set_destroy_with_parent(GTK_WINDOW(dialog), TRUE);
        gtk_window_set_modal(GTK_WINDOW(dialog), TRUE); gtk_window_present(GTK_WINDOW(dialog));
    }
    void build_activity() {
        auto* v = page("activity"); append(v, hero(_("LOCAL HISTORY"), _("What happened in Kavrune"), _("Inspect, save or clear diagnostics stored on this computer. No activity is uploaded.")));
        append(v, note(_("Before sharing: review diagnostics for image paths, drive names, serial numbers and other personal details. Save only when you choose to share. Logs retain recent activity within storage limits.")));
        activity_view_ = gtk_text_view_new(); gtk_text_view_set_editable(GTK_TEXT_VIEW(activity_view_), FALSE); gtk_text_view_set_cursor_visible(GTK_TEXT_VIEW(activity_view_), FALSE);
        accessible_name(activity_view_, _("Recent local activity and saved diagnostics"));
        gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(activity_view_), GTK_WRAP_WORD_CHAR); gtk_widget_add_css_class(activity_view_, "activity-text");
        auto* scroll = gtk_scrolled_window_new(); gtk_widget_set_size_request(scroll, -1, 280); gtk_widget_set_vexpand(scroll, TRUE); gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), activity_view_); gtk_widget_add_css_class(scroll, "step-card"); append(v, scroll);
        std::string log_location;
        try { log_location = log_path(); } catch (const std::exception& error) { log_location = std::string(_("Local log unavailable: ")) + error.what(); }
        auto* location = label(log_location, "card-caption"); gtk_label_set_selectable(GTK_LABEL(location), TRUE); append(v, location);
        auto* row = box(GTK_ORIENTATION_HORIZONTAL, 10); auto* copy = button(_("Copy activity"), "secondary-button"); click(copy, [this] {
            auto* buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(activity_view_)); GtkTextIter start, end; gtk_text_buffer_get_bounds(buffer, &start, &end);
            gchar* text = gtk_text_buffer_get_text(buffer, &start, &end, FALSE); gdk_clipboard_set_text(gtk_widget_get_clipboard(window_), text); g_free(text);
            gtk_label_set_text(GTK_LABEL(activity_status_), _("Displayed activity copied to the clipboard. Review it before pasting into a public report."));
        }); append(row, copy);
        copy_diagnostics_ = button(_("Copy Diagnostics"), "secondary-button");
        accessible_name(copy_diagnostics_, _("Copy structured diagnostics JSON to clipboard"));
        gtk_widget_set_tooltip_text(copy_diagnostics_, _("Copy sanitized structured JSON diagnostics (image, devices, self-test, activity)"));
        click(copy_diagnostics_, [this] { copy_structured_diagnostics(); }); append(row, copy_diagnostics_);
        auto* a = button(_("About Kavrune"), "secondary-button"); click(a, [this] { about(); }); append(row, a); append(v, row);
        auto* saved = box(GTK_ORIENTATION_VERTICAL, 8);
        activity_reload_ = button(_("Reload saved activity"), "secondary-button"); click(activity_reload_, [this] { load_activity(); }); append(saved, activity_reload_);
        activity_export_ = button(_("Save diagnostics to file…"), "secondary-button"); click(activity_export_, [this] { save_activity(); }); append(saved, activity_export_);
        activity_clear_ = button(_("Clear saved activity…"), "secondary-button"); click(activity_clear_, [this] {
            if (auto* dialog = clear_activity_dialog()) gtk_window_present(GTK_WINDOW(dialog));
        }); append(saved, activity_clear_); append(v, saved);
        activity_status_ = label(_("Saved diagnostics are local. Reload, save and clear are available after an active operation finishes."), "card-caption"); append(v, activity_status_);
        append(v, note(_("Preview software. Hardware qualification, boot compatibility testing and security review remain release requirements.")));
        load_activity();
    }
    void build() {
        window_ = adw_application_window_new(GTK_APPLICATION(app_)); gtk_window_set_title(GTK_WINDOW(window_), "Kavrune"); gtk_window_set_default_size(GTK_WINDOW(window_), 1120, 900);
        settings_ = GTK_SETTINGS(g_object_ref(gtk_widget_get_settings(window_)));
        motion_changed_ = g_signal_connect(settings_, "notify::gtk-enable-animations", G_CALLBACK(+[](GObject*, GParamSpec*, gpointer data) { static_cast<Desktop*>(data)->update_motion(); }), this);
        gtk_widget_set_size_request(window_, 420, 480);
        gtk_widget_add_css_class(window_, "kavrune"); gtk_window_set_icon_name(GTK_WINDOW(window_), "org.kavrune.Kavrune");
        g_signal_connect(window_, "close-request", G_CALLBACK(+[](GtkWindow*, gpointer data) -> gboolean {
            auto* self = static_cast<Desktop*>(data);
            if (self->busy_) {
                self->close_after_ = true; if (self->can_cancel_) self->cancel_->store(true);
                self->report(_("Closing when the operation stops"), self->can_cancel_ ? _("Cancellation requested. Waiting for the drive to be safely released…") : _("Formatting must finish before the app can close."));
                return TRUE;
            }
            self->alive_ = false; return FALSE;
        }), this);
        auto* outer = box(GTK_ORIENTATION_VERTICAL, 0); auto* header = adw_header_bar_new();
        auto* title = adw_window_title_new("Kavrune", _("USB creator for Linux")); adw_header_bar_set_title_widget(ADW_HEADER_BAR(header), title);
        auto* badge = label(_("v" KAVRUNE_VERSION), "preview-badge"); gtk_label_set_wrap(GTK_LABEL(badge), FALSE); adw_header_bar_pack_start(ADW_HEADER_BAR(header), badge);
        auto* help = gtk_button_new_from_icon_name("help-browser-symbolic"); gtk_widget_set_tooltip_text(help, _("How to use Kavrune (F1)")); accessible_name(help, _("How to use Kavrune")); click(help, [this] { g_action_group_activate_action(G_ACTION_GROUP(app_), "nav-help", nullptr); }); adw_header_bar_pack_end(ADW_HEADER_BAR(header), help); append(outer, header);
        split_ = adw_overlay_split_view_new(); gtk_widget_set_vexpand(split_, TRUE); append(outer, split_);
        adw_overlay_split_view_set_min_sidebar_width(ADW_OVERLAY_SPLIT_VIEW(split_), 240); adw_overlay_split_view_set_max_sidebar_width(ADW_OVERLAY_SPLIT_VIEW(split_), 240);
        auto* menu = gtk_button_new_from_icon_name("open-menu-symbolic"); gtk_widget_set_tooltip_text(menu, _("Show navigation"));
        accessible_name(menu, _("Show navigation"));
        click(menu, [this] { adw_overlay_split_view_set_show_sidebar(ADW_OVERLAY_SPLIT_VIEW(split_), !adw_overlay_split_view_get_show_sidebar(ADW_OVERLAY_SPLIT_VIEW(split_))); }); adw_header_bar_pack_start(ADW_HEADER_BAR(header), menu);
        g_object_bind_property(split_, "collapsed", menu, "visible", G_BINDING_SYNC_CREATE);
        auto* breakpoint = adw_breakpoint_new(adw_breakpoint_condition_new_length(ADW_BREAKPOINT_CONDITION_MAX_WIDTH, 840, ADW_LENGTH_UNIT_SP));
        GValue collapsed = G_VALUE_INIT; g_value_init(&collapsed, G_TYPE_BOOLEAN); g_value_set_boolean(&collapsed, TRUE);
        adw_breakpoint_add_setter(breakpoint, G_OBJECT(split_), "collapsed", &collapsed); g_value_unset(&collapsed);
        g_signal_connect(breakpoint, "apply", G_CALLBACK(+[](AdwBreakpoint*, gpointer data) { gtk_widget_add_css_class(static_cast<Desktop*>(data)->window_, "compact"); }), this);
        g_signal_connect(breakpoint, "unapply", G_CALLBACK(+[](AdwBreakpoint*, gpointer data) { gtk_widget_remove_css_class(static_cast<Desktop*>(data)->window_, "compact"); }), this);
        adw_application_window_add_breakpoint(ADW_APPLICATION_WINDOW(window_), breakpoint);
        sidebar_ = box(GTK_ORIENTATION_VERTICAL, 0); gtk_widget_add_css_class(sidebar_, "app-sidebar");
        auto* sidebar_scroll = gtk_scrolled_window_new();
        gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(sidebar_scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
        gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(sidebar_scroll), sidebar_);
        adw_overlay_split_view_set_sidebar(ADW_OVERLAY_SPLIT_VIEW(split_), sidebar_scroll);
        auto* brand = box(GTK_ORIENTATION_VERTICAL, 8); gtk_widget_add_css_class(brand, "brand");
        auto* logo = gtk_image_new_from_resource("/org/kavrune/Kavrune/icon.svg"); gtk_image_set_pixel_size(GTK_IMAGE(logo), 44); gtk_widget_set_halign(logo, GTK_ALIGN_START); append(brand, logo);
        append(brand, label("Kavrune", "brand-name")); append(brand, label(_("Your USB, step by step"), "brand-subtitle")); append(sidebar_, brand);
        auto* navigation = gtk_list_box_new(); gtk_widget_add_css_class(navigation, "sidebar-list"); gtk_list_box_set_selection_mode(GTK_LIST_BOX(navigation), GTK_SELECTION_SINGLE); append(sidebar_, navigation);
        navigation_ = navigation;
        struct Item { const char* name; const char* title; const char* description; const char* icon; };
        const Item items[] = {{"create", _("Create USB"), _("Try or install a system"), "media-playback-start-symbolic"}, {"format", _("Format USB"), _("Make space for files"), "drive-removable-media-symbolic"}, {"backup", _("Back up USB"), _("Save a complete copy"), "document-save-symbolic"}, {"check", _("Check download"), _("Verify your download"), "emblem-ok-symbolic"}, {"scan", _("Check USB"), _("Read for errors; keeps files"), "edit-find-symbolic"}, {"activity", _("Activity"), _("Results and details"), "view-list-symbolic"}, {"help", _("How to use"), _("Start here and get help"), "help-browser-symbolic"}};
        unsigned shortcut_index = 1;
        for (const auto& item : items) {
            auto* r = gtk_list_box_row_new(); auto* contents = box(GTK_ORIENTATION_HORIZONTAL, 13); gtk_widget_add_css_class(contents, "nav-item");
            append(contents, gtk_image_new_from_icon_name(item.icon)); auto* words = box(GTK_ORIENTATION_VERTICAL, 3); append(words, label(item.title, "nav-label")); append(words, label(item.description, "nav-description")); append(contents, words); gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(r), contents);
            g_object_set_data_full(G_OBJECT(r), "page", g_strdup(item.name), g_free); gtk_list_box_append(GTK_LIST_BOX(navigation), r);
            // Real application actions also make all pages keyboard accessible.
            const std::string action_name = std::string("nav-") + item.name;
            auto* action = g_simple_action_new(action_name.c_str(), nullptr);
            auto* callback = new Fn([this, navigation, r] {
                if (!alive_) return;
                gtk_list_box_select_row(GTK_LIST_BOX(navigation), GTK_LIST_BOX_ROW(r));
                if (adw_overlay_split_view_get_collapsed(ADW_OVERLAY_SPLIT_VIEW(split_))) adw_overlay_split_view_set_show_sidebar(ADW_OVERLAY_SPLIT_VIEW(split_), FALSE);
            });
            g_signal_connect_data(action, "activate", G_CALLBACK(+[](GSimpleAction*, GVariant*, gpointer data) { (*static_cast<Fn*>(data))(); }),
                callback, +[](gpointer data, GClosure*) { delete static_cast<Fn*>(data); }, G_CONNECT_DEFAULT);
            g_action_map_add_action(G_ACTION_MAP(app_), G_ACTION(action)); g_object_unref(action);
            const std::string accelerator = "<Primary>" + std::to_string(shortcut_index++);
            const char* accelerators[] = {accelerator.c_str(), nullptr};
            gtk_application_set_accels_for_action(GTK_APPLICATION(app_), ("app." + action_name).c_str(), accelerators);
        }
        auto* filler = box(GTK_ORIENTATION_VERTICAL, 0); gtk_widget_set_vexpand(filler, TRUE); append(sidebar_, filler);
        device_status_ = label(_("Checking connected drives…"), "sidebar-footer"); append(sidebar_, device_status_);
        auto* main = box(GTK_ORIENTATION_VERTICAL, 0); gtk_widget_set_hexpand(main, TRUE); adw_overlay_split_view_set_content(ADW_OVERLAY_SPLIT_VIEW(split_), main);
        stack_ = gtk_stack_new(); gtk_stack_set_transition_type(GTK_STACK(stack_), GTK_STACK_TRANSITION_TYPE_CROSSFADE); gtk_stack_set_transition_duration(GTK_STACK(stack_), 150); gtk_widget_set_vexpand(stack_, TRUE); append(main, stack_);
        device_model_ = gtk_string_list_new(nullptr);
        kavrune::ui::replace_device_choices(device_model_, _("Choose a USB drive…"), {});
        build_create(); build_format(); build_backup(); build_check(); build_scan(); build_activity(); build_help();
        g_signal_connect(navigation, "row-selected", G_CALLBACK(+[](GtkListBox*, GtkListBoxRow* row, gpointer data) {
            if (row) {
                auto* self = static_cast<Desktop*>(data);
                gtk_stack_set_visible_child_name(GTK_STACK(self->stack_), static_cast<const char*>(g_object_get_data(G_OBJECT(row), "page")));
                if (adw_overlay_split_view_get_collapsed(ADW_OVERLAY_SPLIT_VIEW(self->split_))) adw_overlay_split_view_set_show_sidebar(ADW_OVERLAY_SPLIT_VIEW(self->split_), FALSE);
            }
        }), this); gtk_list_box_select_row(GTK_LIST_BOX(navigation), gtk_list_box_get_row_at_index(GTK_LIST_BOX(navigation), 0));
        g_signal_connect(navigation, "row-activated", G_CALLBACK(+[](GtkListBox*, GtkListBoxRow*, gpointer data) {
            auto* self = static_cast<Desktop*>(data);
            if (adw_overlay_split_view_get_collapsed(ADW_OVERLAY_SPLIT_VIEW(self->split_))) adw_overlay_split_view_set_show_sidebar(ADW_OVERLAY_SPLIT_VIEW(self->split_), FALSE);
        }), this);
        progress_card_ = box(GTK_ORIENTATION_VERTICAL, 10); gtk_widget_add_css_class(progress_card_, "progress-card"); auto* top = box(GTK_ORIENTATION_HORIZONTAL, 12);
        progress_spinner_ = gtk_spinner_new(); gtk_widget_set_visible(progress_spinner_, FALSE); append(top, progress_spinner_);
        progress_title_ = label(_("Ready"), "progress-title"); gtk_widget_set_hexpand(progress_title_, TRUE); append(top, progress_title_);
        cancel_button_ = button(_("Cancel"), "secondary-button"); click(cancel_button_, [this] {
            if (busy_ && can_cancel_) { cancel_->store(true); gtk_widget_set_sensitive(cancel_button_, FALSE); apply_progress(progress_current_, progress_test_files_); }
        }); append(top, cancel_button_); append(progress_card_, top); progress_bar_ = gtk_progress_bar_new(); gtk_progress_bar_set_show_text(GTK_PROGRESS_BAR(progress_bar_), TRUE); append(progress_card_, progress_bar_); progress_detail_ = label("", "status-text"); gtk_label_set_selectable(GTK_LABEL(progress_detail_), TRUE); append(progress_card_, progress_detail_);
        accessible_name(progress_bar_, _("Current operation progress"));
        gtk_accessible_update_relation(GTK_ACCESSIBLE(progress_bar_), GTK_ACCESSIBLE_RELATION_LABELLED_BY, progress_title_, nullptr, -1);
        gtk_accessible_update_relation(GTK_ACCESSIBLE(progress_bar_), GTK_ACCESSIBLE_RELATION_DESCRIBED_BY, progress_detail_, nullptr, -1);
        progress_expander_ = gtk_expander_new(_("Technical details")); progress_technical_ = label("", "technical-text"); gtk_label_set_selectable(GTK_LABEL(progress_technical_), TRUE); gtk_expander_set_child(GTK_EXPANDER(progress_expander_), progress_technical_); append(progress_card_, progress_expander_);
        append(main, progress_card_); gtk_widget_set_visible(progress_card_, FALSE);
        auto* self_test_action = g_simple_action_new("self-test", nullptr);
        g_signal_connect(self_test_action, "activate", G_CALLBACK(+[](GSimpleAction*, GVariant*, gpointer data) { auto* self = static_cast<Desktop*>(data); if (self->alive_) self->safe_test(); }), this);
        g_action_map_add_action(G_ACTION_MAP(app_), G_ACTION(self_test_action)); g_object_unref(self_test_action);
        auto* close = g_simple_action_new("close", nullptr);
        g_signal_connect(close, "activate", G_CALLBACK(+[](GSimpleAction*, GVariant*, gpointer data) {
            auto* self = static_cast<Desktop*>(data); if (self->alive_) gtk_window_close(GTK_WINDOW(self->window_));
        }), this); g_action_map_add_action(G_ACTION_MAP(app_), G_ACTION(close)); g_object_unref(close);
        const char* close_keys[] = {"<Primary>q", "<Primary>w", nullptr}; gtk_application_set_accels_for_action(GTK_APPLICATION(app_), "app.close", close_keys);
        const char* help_keys[] = {"F1", "<Primary>7", nullptr}; gtk_application_set_accels_for_action(GTK_APPLICATION(app_), "app.nav-help", help_keys);
        update_motion();
        adw_application_window_set_content(ADW_APPLICATION_WINDOW(window_), outer); sync_selection(); update_controls();
        record(_("Kavrune " KAVRUNE_VERSION " opened. No drive changes occur until an operation is explicitly confirmed."));
    }
public:
    explicit Desktop(AdwApplication* app) : app_(app) { build(); }
    ~Desktop() { alive_ = false; cancel_->store(true); release_session(); if (timer_) g_source_remove(timer_); if (progress_timer_) g_source_remove(progress_timer_); if (copy_feedback_timer_) g_source_remove(copy_feedback_timer_); if (motion_changed_) g_signal_handler_disconnect(settings_, motion_changed_); g_clear_object(&settings_); g_clear_object(&device_model_); }
    void start() {
        gtk_window_present(GTK_WINDOW(window_)); refresh_devices(); timer_ = g_timeout_add_seconds(4, +[](gpointer data) -> gboolean {
            auto* self = static_cast<Desktop*>(data);
            if (!self->alive_) { self->timer_ = 0; return G_SOURCE_REMOVE; }
            self->refresh_devices(); return G_SOURCE_CONTINUE;
        }, this);
    }
    void smoke_close() { if (alive_ && !busy_) { alive_ = false; gtk_window_destroy(GTK_WINDOW(window_)); } }
    void present() { if (alive_) gtk_window_present(GTK_WINDOW(window_)); }
};
struct Options { bool smoke = false, startup_failed = false; std::shared_ptr<Desktop> desktop; };
}

#ifndef KAVRUNE_DESKTOP_TEST
int main(int argc, char** argv) {
    Options options;
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--smoke-test") options.smoke = true;
        else if (std::string(argv[i]) == "--version") { puts("Kavrune " KAVRUNE_VERSION); return 0; }
        else if (std::string(argv[i]) == "--help") { puts("Kavrune — Linux-native USB media utility\nUsage: kavrune [--smoke-test] [--version]\nRun as your ordinary desktop user. Authorization is requested per operation."); return 0; }
        else { fprintf(stderr, "Unknown option: %s\n", argv[i]); return 2; }
    }
    if (geteuid() == 0) { fputs("Kavrune refuses to run its graphical interface as root. Launch it as your ordinary desktop user; UDisks2 and Polkit authorize individual operations.\n", stderr); return 1; }
    setlocale(LC_ALL, "");
#ifdef KAVRUNE_LOCALE_DIR
    bindtextdomain("kavrune", KAVRUNE_LOCALE_DIR);
#endif
    bind_textdomain_codeset("kavrune", "UTF-8"); textdomain("kavrune");
    const auto flags = options.smoke ? G_APPLICATION_NON_UNIQUE : G_APPLICATION_DEFAULT_FLAGS;
    auto* application = adw_application_new("org.kavrune.Kavrune", flags);
    g_signal_connect(application, "activate", G_CALLBACK(+[](GApplication* app, gpointer data) {
        auto* options = static_cast<Options*>(data);
        if (!options->desktop) {
            auto* css = gtk_css_provider_new(); gtk_css_provider_load_from_resource(css, "/org/kavrune/Kavrune/style.css");
            gtk_style_context_add_provider_for_display(gdk_display_get_default(), GTK_STYLE_PROVIDER(css), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION); g_object_unref(css);
            try { options->desktop = std::make_shared<Desktop>(ADW_APPLICATION(app)); options->desktop->start(); }
            catch (const std::exception& error) { options->startup_failed = true; fprintf(stderr, "Kavrune could not start: %s\n", error.what()); g_application_quit(app); return; }
            if (options->smoke) g_timeout_add(2000, +[](gpointer p) -> gboolean { static_cast<Options*>(p)->desktop->smoke_close(); return G_SOURCE_REMOVE; }, options);
        } else options->desktop->present();
    }), &options);
    // Private options were handled above; GTK receives only the executable name.
    int run_argc = 1; const int status = g_application_run(G_APPLICATION(application), run_argc, argv);
    options.desktop.reset(); g_object_unref(application); return options.startup_failed ? 1 : status;
}
#endif
