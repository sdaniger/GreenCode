#include "internal.hpp"

#include <algorithm>
#include <set>

#include "../shell/internal.hpp"  // shell::ellipsize

#include "greencode/ui/app.hpp"

namespace greencode::ui::inspector {

namespace {

constexpr float kRowHeight = 24.f;
constexpr float kIndentWidth = 14.f;
constexpr float kIconSize = 14.f;

// Directories to skip during traversal.
bool should_ignore(const std::filesystem::path& p) {
    std::string name = p.filename().string();
    static const std::set<std::string> kIgnore = {
        ".git", "build", "node_modules", "target", "__pycache__",
        ".build", "DerivedData", ".idea", ".vscode", "dist", "out",
    };
    return kIgnore.count(name) > 0 || (!name.empty() && name[0] == '.');
}

struct TreeNode {
    std::filesystem::path path;
    std::string display_name;
    bool is_dir = false;
    bool is_error = false;
    bool expanded = false;
    bool loaded = false;
    int depth = 0;
    std::vector<std::unique_ptr<TreeNode>> children;
};

void load_children(TreeNode& node) {
    if (node.loaded || !node.is_dir) return;
    node.loaded = true;
    std::error_code ec;
    std::vector<std::filesystem::directory_entry> entries;
    for (auto it = std::filesystem::directory_iterator(node.path, ec);
         !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
        entries.push_back(*it);
    }
    const std::string read_error = ec ? ec.message() : std::string();
    ec.clear();
    // Sort: directories first, then files, each alphabetically.
    std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
        bool ad = a.is_directory();
        bool bd = b.is_directory();
        if (ad != bd) return ad > bd;
        return a.path().filename() < b.path().filename();
    });
    for (const auto& e : entries) {
        if (should_ignore(e.path())) continue;
        auto child = std::make_unique<TreeNode>();
        child->path = e.path();
        child->display_name = e.path().filename().string();
        std::error_code type_ec;
        child->is_dir = e.is_directory(type_ec);
        child->depth = node.depth + 1;
        node.children.push_back(std::move(child));
    }
    if (!read_error.empty()) {
        auto err = std::make_unique<TreeNode>();
        err->path = node.path;
        err->display_name = "Cannot open folder: " + read_error;
        err->is_error = true;
        err->depth = node.depth + 1;
        node.children.push_back(std::move(err));
    }
}

void flatten_visible(TreeNode& node, std::vector<TreeNode*>& out) {
    for (auto& child : node.children) {
        out.push_back(child.get());
        if (child->is_dir && child->expanded) {
            load_children(*child);
            flatten_visible(*child, out);
        }
    }
}

}  // namespace

struct FileExplorer::Impl {
    AppState& state;
    std::filesystem::path cwd;
    std::unique_ptr<TreeNode> root;
    std::vector<TreeNode*> visible;  // flattened visible rows
    float scroll_y = 0.f;
    bool needs_rebuild = true;

    explicit Impl(AppState& s) : state(s) {}

    void rebuild() {
        visible.clear();
        if (root) {
            load_children(*root);
            root->expanded = true;
            flatten_visible(*root, visible);
        }
        needs_rebuild = false;
    }

    void set_cwd(const std::filesystem::path& dir) {
        cwd = dir;
        root = std::make_unique<TreeNode>();
        root->path = dir;
        root->display_name = dir.filename().string();
        if (root->display_name.empty()) root->display_name = dir.string();
        root->is_dir = true;
        root->depth = 0;
        needs_rebuild = true;
        scroll_y = 0.f;
    }
};

FileExplorer::FileExplorer(AppState& state) : impl_(std::make_unique<Impl>(state)) {}
FileExplorer::~FileExplorer() = default;

void FileExplorer::set_cwd(const std::filesystem::path& cwd) {
    impl_->set_cwd(cwd);
}

void FileExplorer::refresh() {
    impl_->needs_rebuild = true;
    if (impl_->root) {
        // Reset loaded flags so children re-scan.
        std::function<void(TreeNode&)> reset = [&](TreeNode& n) {
            n.loaded = false;
            n.children.clear();
            for (auto& c : n.children) reset(*c);
        };
        reset(*impl_->root);
    }
}

void FileExplorer::render(IRenderer& r, Rect bounds) {
    if (bounds.empty()) return;
    auto& th = r.theme();
    auto& impl = *impl_;

    if (impl.needs_rebuild) impl.rebuild();

    // No background fill — blend transparently into the parent's
    // content_bg surface. The unified 40px sub-header with breadcrumb
    // is rendered by InspectorDock above this pane.

    // Tree area fills the entire pane (no internal breadcrumb bar).
    Rect tree_area = bounds;
    if (tree_area.empty()) return;

    // Top padding for breathing room below the sub-header hairline.
    tree_area.y += 4.f;
    tree_area.h -= 4.f;
    if (tree_area.empty()) return;

    r.push_clip(tree_area);

    float y = tree_area.y - impl.scroll_y;
    int visible_rows = static_cast<int>(tree_area.h / kRowHeight) + 2;

    for (size_t i = 0; i < impl.visible.size(); ++i) {
        if (static_cast<int>(i) < static_cast<int>(impl.scroll_y / kRowHeight) - 1) continue;
        if (static_cast<int>(i) > static_cast<int>(impl.scroll_y / kRowHeight) + visible_rows) break;

        TreeNode* node = impl.visible[i];
        Rect row = {tree_area.x, y, tree_area.w, kRowHeight};
        if (row.bottom() < tree_area.y) { y += kRowHeight; continue; }
        if (row.y > tree_area.bottom()) break;

        // Clamp the indent so the disclosure chevron, icon and label always
        // stay inside the panel (see clamp_tree_indent). Without this, deep
        // rows push the chevron towards the right edge while the label rect
        // shrinks to zero or negative width and disappears — leaving a column
        // of stray ">" glyphs along the panel's right edge.
        const std::string& line = node->display_name;
        if (node->is_error) {
            float e_indent = clamp_tree_indent(node->depth, row.w, kIndentWidth, kIconSize);
            Rect label_rect = {row.x + 8.f + e_indent + 14.f, row.y,
                               row.right() - row.x - e_indent - 26.f, kRowHeight};
            if (label_rect.w > 4.f) {
                const std::string shown = shell::ellipsize(r, line, label_rect.w,
                                                           metrics::TEXT_UI_XS, FontStyle::Ui);
                r.push_clipped_text(shown, label_rect, metrics::TEXT_UI_XS,
                                    th.destructive, FontStyle::Ui, true);
            }
            y += kRowHeight;
            continue;
        }

        float indent = clamp_tree_indent(node->depth, row.w, kIndentWidth, kIconSize);

        // Disclosure triangle for directories.
        float icon_x = row.x + 8.f + indent;
        if (node->is_dir) {
            Rect arrow = {icon_x, row.y + (kRowHeight - 10.f) * 0.5f, 10.f, 10.f};
            r.draw_icon(node->expanded ? IconId::ChevronDown : IconId::ChevronRightSm,
                        arrow, th.text_tertiary);
            icon_x += 14.f;
        } else {
            icon_x += 14.f;
        }

        // File/folder icon.
        Rect icon_rect = {icon_x, row.y + (kRowHeight - kIconSize) * 0.5f,
                          kIconSize, kIconSize};
        Color icon_color = node->is_dir ? th.accent : th.text_secondary;
        r.draw_icon(node->is_dir
                        ? (node->expanded ? IconId::FolderOpen : IconId::Folder)
                        : IconId::File,
                    icon_rect, icon_color);
        icon_x += kIconSize + 6.f;

        // Label — ellipsized with a trailing "..." rather than clipped
        // mid-word, so file names stay readable at narrow dock widths.
        Rect label_rect = {icon_x, row.y, row.right() - icon_x - 4.f, kRowHeight};
        Color text_color = node->is_dir ? th.foreground : th.text_secondary;
        if (label_rect.w > 4.f) {
            const std::string shown = shell::ellipsize(r, node->display_name, label_rect.w,
                                                       metrics::TEXT_UI_SM, FontStyle::Ui);
            r.push_clipped_text(shown, label_rect, metrics::TEXT_UI_SM,
                                text_color, FontStyle::Ui, true);
        }

        y += kRowHeight;
    }

    r.pop_clip();
}

bool FileExplorer::handle_event(const InputEvent& ev, Rect bounds) {
    if (bounds.empty()) return false;
    auto& impl = *impl_;

    // Tree area matches render: full bounds with 4px top padding.
    Rect tree_area = bounds;
    tree_area.y += 4.f;
    tree_area.h -= 4.f;
    if (tree_area.empty()) return false;

    switch (ev.type) {
        case InputEvent::Type::Scroll: {
            if (!tree_area.contains(ev.pos)) return false;
            impl.scroll_y -= ev.delta.y;
            float max_scroll = std::max(0.f,
                static_cast<float>(impl.visible.size()) * kRowHeight - tree_area.h);
            impl.scroll_y = std::clamp(impl.scroll_y, 0.f, max_scroll);
            return true;
        }

        case InputEvent::Type::MouseDown: {
            if (!tree_area.contains(ev.pos)) return false;
            float local_y = ev.pos.y - tree_area.y + impl.scroll_y;
            int idx = static_cast<int>(local_y / kRowHeight);
            if (idx < 0 || idx >= static_cast<int>(impl.visible.size())) return true;

            TreeNode* node = impl.visible[static_cast<size_t>(idx)];
            if (node->is_error) return true;
            if (node->is_dir) {
                node->expanded = !node->expanded;
                impl.needs_rebuild = true;
            } else {
                // Open file in preview.
                impl.state.open_preview_file(node->path);
            }
            return true;
        }

        default:
            return false;
    }
}

}  // namespace greencode::ui::inspector
