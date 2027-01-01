#include "internal.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sys/stat.h>
#include <thread>

namespace greencode::ui {
namespace {

// Dispatches one hit region. Returns true when the click was consumed.
// Regions belonging to closed popovers are ignored (stale-frame safety).
bool dispatch_hit(chat::ChatCtx& ctx, const chat::HitRegion& hit, const InputEvent& ev) {
    using chat::HitKind;
    AppState& st = ctx.state;
    auto rt = st.active_runtime();

    switch (hit.kind) {
        case HitKind::ToggleWorkLog: {
            if (!rt || static_cast<size_t>(hit.a) >= rt->turns.size()) return false;
            TranscriptTurn& t = rt->turns[hit.a];
            t.work_logs_expanded = !t.work_logs_expanded;
            return true;
        }
        case HitKind::ToggleToolOutput: {
            if (ctx.expanded_outputs.count(hit.payload) != 0)
                ctx.expanded_outputs.erase(hit.payload);
            else
                ctx.expanded_outputs.insert(hit.payload);
            return true;
        }
        case HitKind::CopyCode: {
            if (st.window) st.window->clipboard_set(hit.payload);
            ctx.copied_hash = chat::fnv1a(hit.payload);
            ctx.copied_until_t = ctx.anim_t + 1.5f;
            st.push_toast("Copied to clipboard");
            return true;
        }
        case HitKind::CodeWrap: {
            const uint64_t key = chat::fnv1a(hit.payload);
            if (ctx.wrapped_code.erase(key) == 0) ctx.wrapped_code.insert(key);
            for (chat::TurnLayout& L : ctx.turn_layouts) L.valid = false;
            return true;
        }
        case HitKind::ToggleUserMessage:
            if (ctx.expanded_user.erase(hit.a) == 0) ctx.expanded_user.insert(hit.a);
            ctx.stick_bottom = false;  // the message stays where it was clicked
            return true;
        case HitKind::EditUserMessage:
            if (rt && !rt->running && hit.a < rt->turns.size() &&
                rt->turns[hit.a].kind == TranscriptTurn::Kind::User &&
                !st.is_ephemeral_draft(st.active_session_id)) {
                if (ctx.editing_user_turn == std::string::npos) {
                    ctx.editing_backup_text = ctx.composer.text;
                    ctx.editing_backup_images = ctx.composer.images;
                }
                ctx.editing_user_turn = hit.a;
                ctx.composer.text = rt->turns[hit.a].text;
                ctx.composer.images = rt->turns[hit.a].images;
                ctx.composer.cursor = ctx.composer.text.size();
                ctx.composer.clear_selection();
                ctx.composer.clear_history_recall();
                ctx.composer.focused = true;
            }
            return true;
        case HitKind::CancelEditUserMessage:
            if (ctx.editing_user_turn != std::string::npos) {
                ctx.composer.text = std::move(ctx.editing_backup_text);
                ctx.composer.images = std::move(ctx.editing_backup_images);
                ctx.editing_backup_text.clear();
                ctx.editing_backup_images.clear();
                ctx.composer.cursor = ctx.composer.text.size();
                ctx.composer.clear_selection();
                ctx.editing_user_turn = std::string::npos;
            }
            return true;
        case HitKind::WorkLogOpenFile: {
            if (!hit.payload.empty()) {
                std::filesystem::path p(hit.payload);
                if (!p.is_absolute() && !st.active_cwd.empty()) p = st.active_cwd / p;
                std::error_code ec;
                if (std::filesystem::exists(p, ec) && !std::filesystem::is_directory(p, ec)) {
                    st.open_preview_file(p);
                } else {
                    st.push_toast(tr(st, "File not found", "ファイルが見つかりません"), hit.payload, true);
                }
            }
            return true;
        }
        case HitKind::FindField:
            ctx.find.focused = true;
            ctx.composer.focused = false;
            return true;
        case HitKind::FindPrev:
        case HitKind::FindNext:
            ctx.find.focused = true;
            chat::find_step(ctx, hit.kind == HitKind::FindNext ? 1 : -1);
            return true;
        case HitKind::FindClose:
            chat::find_close(ctx);
            return true;
        case HitKind::TrailJump:
            if (hit.a < ctx.turn_tops.size())
                chat::transcript_glide_to(ctx, std::max(0.f, ctx.turn_tops[hit.a] - chat::kContentPadTop));
            return true;
        case HitKind::SelMenuCopy: {
            const std::string text = chat::transcript_selected_text(ctx);
            if (!text.empty() && st.window) {
                st.window->clipboard_set(text);
                st.push_toast("Copied to clipboard");
            }
            chat::transcript_clear_selection(ctx);
            return true;
        }
        case HitKind::SelMenuQuote:
            chat::quote_selection_into_composer(ctx);
            return true;
        case HitKind::OpenLink:
            st.open_link(hit.payload);
            return true;
        case HitKind::OpenSubagentThread:
            if (!hit.payload.empty()) st.open_thread(hit.payload);
            return true;
        case HitKind::OpenComputerScreen:
            st.open_right_tab(RightTab::Screen);
            return true;
        case HitKind::EditedFilesToggle: {
            if (!rt || static_cast<size_t>(hit.a) >= rt->turns.size()) return false;
            TranscriptTurn& t = rt->turns[hit.a];
            t.edited_files_expanded = !t.edited_files_expanded;
            return true;
        }
        case HitKind::EditedFilesReview:
            st.open_review(hit.payload);
            return true;
        case HitKind::EditedFilesUndo:
            st.undo_turn_edits(hit.a);
            ctx.file_diff_cache.clear();
            return true;
        case HitKind::EditedFileOpen: {
            std::filesystem::path p(hit.payload);
            if (p.is_relative() && !st.active_cwd.empty()) p = st.active_cwd / p;
            std::error_code ec;
            if (std::filesystem::is_regular_file(p, ec)) {
                st.open_preview_file(p.lexically_normal());
            } else {
                st.open_right_tab(RightTab::Diff);
            }
            return true;
        }
        case HitKind::EditedFileReveal: {
            std::filesystem::path p(hit.payload);
            if (p.is_relative() && !st.active_cwd.empty()) p = st.active_cwd / p;
            std::error_code ec;
            if (std::filesystem::is_regular_file(p, ec)) {
                st.open_preview_file(p.lexically_normal());
            } else if (std::filesystem::is_directory(p, ec)) {
                st.open_right_tab(RightTab::Explorer);
            } else {
                st.open_right_tab(RightTab::Diff);
            }
            return true;
        }
        case HitKind::EditedFileToggleDiff: {
            const std::string key = std::to_string(hit.a) + ":" + hit.payload;
            if (ctx.expanded_file_diffs.count(key) != 0) {
                ctx.expanded_file_diffs.erase(key);
                ctx.file_diff_cache.erase(key);
            } else {
                ctx.expanded_file_diffs.insert(key);
            }
            return true;
        }
        case HitKind::ScrollToBottom:
            chat::transcript_glide_to(ctx, -1.f);
            return true;
        case HitKind::HeroChip:
            ctx.composer.focused = true;
            chat::composer_insert_text(ctx, hit.payload);
            return true;
        case HitKind::ProjectButton:
            // a=0: centered hero pill (below); a=1: composer context chip (above).
            open_project_picker_at(st, hit.rect, hit.a == 1, hit.a != 1);
            return true;
        case HitKind::ComposerArea:
            if (ev.click_count >= 2) {
                chat::composer_select_word(ctx, ev.pos, ev.click_count >= 3);
            } else {
                chat::composer_focus_click(ctx, ev.pos);
            }
            return true;
        case HitKind::ComposerSend:
            chat::composer_send(ctx);
            return true;
        case HitKind::ComposerStop:
            st.cancel_active_turn();
            return true;
        case HitKind::ComposerAttach: {
            st.plus_menu_open = !st.plus_menu_open || !ctx.composer.branch_menu.empty();
            ctx.composer.branch_menu.clear();
            ctx.composer.window_submenu_open = false;
            if (st.plus_menu_open) {
                st.model_picker_open = false;
                st.access_picker_open = false;
            }
            return true;
        }
        case HitKind::BranchMenuToggle: {
            if (st.plus_menu_open) {
                st.plus_menu_open = false;
                return true;
            }
            auto list = git::branches(st.active_cwd);
            if (!list || list.value().empty()) {
                st.push_toast("No branches to switch to", list ? "Commit something first." : list.err, true);
                return true;
            }
            // Current branch first, GreenCode's own worktree branches last. shortcut: 15 rows, add search when that is not enough.
            const std::string current = current_branch_chip_text(st);
            auto& names = ctx.composer.branch_menu;
            names = std::move(list.value());
            auto rank = [&](const std::string& n) { return n == current ? 0 : n.rfind("gc/", 0) == 0 ? 2 : 1; };
            std::stable_sort(names.begin(), names.end(),
                             [&](const auto& x, const auto& y) { return rank(x) < rank(y); });
            if (names.size() > 15) names.resize(15);
            st.plus_menu_open = true;
            st.model_picker_open = false;
            st.access_picker_open = false;
            return true;
        }
        case HitKind::BranchSelect: {
            st.plus_menu_open = false;
            if (hit.payload == current_branch_chip_text(st)) return true;
            if (st.any_running()) {
                st.push_toast(tr(st, "Branch not switched", "ブランチを切り替えられません"),
                              tr(st, "Wait for the running thread to finish first.", "実行中のスレッドが終わってから切り替えてください。"), true);
                return true;
            }
            if (auto res = git::checkout(st.active_cwd, hit.payload); !res) {
                st.push_toast(tr(st, "Branch not switched", "ブランチを切り替えられません"), res.err, true);
            } else {
                branch_chip_refresh(st);
                ++st.files_revision;  // Review and Source control re-read the tree
                st.push_toast(tr(st, "Switched branch", "ブランチを切り替えました"), hit.payload);
            }
            return true;
        }
        case HitKind::PlusMenuFiles: {
            st.plus_menu_open = false;
            ctx.composer.window_submenu_open = false;
            ctx.composer.focused = true;
            if (st.window) {
                std::optional<std::string> picked = st.window->open_file_dialog();
                if (picked && !picked->empty()) {
                    chat::composer_attach_file(ctx, *picked);
                }
            }
            return true;
        }
        case HitKind::PlusMenuAttachWindow: {
            if (hit.a == 1) {
                ctx.composer.window_submenu_open = false;
                return true;
            }
            ctx.composer.window_menu_items = st.window
                                                 ? st.window->list_capturable_windows()
                                                 : std::vector<PlatformWindow::CapturableWindow>{};
            ctx.composer.window_submenu_open = true;
            return true;
        }
        case HitKind::PlusMenuWindowSelect: {
            st.plus_menu_open = false;
            ctx.composer.window_submenu_open = false;
            ctx.composer.focused = true;
            if (st.window) {
                if (auto img = st.window->capture_window_image(hit.a)) {
                    img->name = hit.payload.empty() ? "Window screenshot" : hit.payload;
                    chat::composer_add_image(ctx, std::move(*img));
                    st.push_toast(tr(st, "Window attached", "ウィンドウを添付しました"), img->name);
                } else {
                    st.push_toast(tr(st, "Capture failed", "ウィンドウの取得に失敗しました"),
                                  tr(st, "Grant Screen Recording permission in System Settings",
                                     "システム設定で画面収録の権限を許可してください"), true);
                }
            }
            return true;
        }
        case HitKind::PlusMenuDebug:
            st.plus_menu_open = false;
            ctx.composer.pending_debug_mode = !ctx.composer.pending_debug_mode;
            ctx.composer.focused = true;
            return true;
        case HitKind::PlusMenuFast:
            st.plus_menu_open = false;
            ctx.composer.pending_fast_mode = !ctx.composer.pending_fast_mode;
            st.set_active_effort(ctx.composer.pending_fast_mode ? std::optional<std::string>("low")
                                                                : std::nullopt);
            (void)st.save_config();
            return true;
        case HitKind::ErrorToggleDetails:
            if (ctx.expanded_error_details.count(hit.a) != 0) ctx.expanded_error_details.erase(hit.a);
            else ctx.expanded_error_details.insert(hit.a);
            return true;
        case HitKind::TurnFork:
            (void)st.fork_active_thread();
            return true;
        case HitKind::TurnPin:
            for (auto& m : st.sessions) {
                if (m.id == st.active_session_id) {
                    m.pinned = !m.pinned;
                    (void)st.save_session_meta(m);
                    st.push_toast(m.pinned ? tr(st, "Thread pinned", "スレッドをピン留め")
                                           : tr(st, "Thread unpinned", "ピン留めを解除"));
                    break;
                }
            }
            return true;
        case HitKind::MissingImageRetry:
            if (st.window) st.window->request_redraw();
            return true;
        case HitKind::MissingImageDownload:
            if (st.window && !hit.payload.empty()) st.window->open_url_external(hit.payload);
            return true;
        case HitKind::PlusMenuGoal: {
            st.plus_menu_open = false;
            ctx.composer.pending_goal_mode = !ctx.composer.pending_goal_mode;
            ctx.composer.focused = true;
            return true;
        }
        case HitKind::PlusMenuPlan: {
            st.plus_menu_open = false;
            const PermissionMode cur = chat::current_mode(ctx);
            st.set_active_mode(cur == PermissionMode::Plan ? PermissionMode::Ask
                                                           : PermissionMode::Plan);
            return true;
        }
        case HitKind::PlusMenuFullAccess: {
            st.plus_menu_open = false;
            const PermissionMode cur = chat::current_mode(ctx);
            st.set_active_mode(cur == PermissionMode::Full ? PermissionMode::Ask
                                                           : PermissionMode::Full);
            return true;
        }
        case HitKind::PlusMenuSideChat: {
            st.plus_menu_open = false;
            ctx.composer.focused = true;
            chat::composer_insert_text(ctx, "/side ");
            return true;
        }
        case HitKind::PlusMenuWorktree: {
            st.plus_menu_open = false;
            (void)st.create_worktree_thread(st.active_cwd);
            return true;
        }
        case HitKind::GoalPause:
            (void)st.control_active_goal("pause");
            return true;
        case HitKind::GoalResume:
            (void)st.control_active_goal("resume");
            return true;
        case HitKind::GoalClear:
            if (ctx.composer.pending_goal_mode) {
                ctx.composer.pending_goal_mode = false;
                return true;
            }
            (void)st.control_active_goal("clear");
            return true;
        case HitKind::DraftWorktreeToggle:
            ctx.composer.draft_use_worktree = !ctx.composer.draft_use_worktree;
            if (ctx.composer.draft_use_worktree && st.is_temporary_draft(st.active_session_id)) {
                st.set_draft_temporary(st.active_session_id, false);
            }
            return true;
        case HitKind::DraftTemporaryToggle: {
            if (st.route != RouteKind::Thread || st.active_session_id.empty()) {
                const std::string sid = st.create_new_thread(st.active_cwd);
                if (!sid.empty()) {
                    st.set_draft_temporary(sid, true);
                    ctx.composer.draft_use_worktree = false;
                }
            } else if (st.is_ephemeral_draft(st.active_session_id)) {
                const bool next = !st.is_temporary_draft(st.active_session_id);
                st.set_draft_temporary(st.active_session_id, next);
                if (next) ctx.composer.draft_use_worktree = false;
            }
            return true;
        }
        case HitKind::PickerAddProvider:
            st.model_picker_open = false;
            ctx.model_picker.handoff_on_select = false;
            st.settings_tab = SettingsTab::Providers;
            st.navigate(RouteKind::Settings);
            return true;
        case HitKind::ModelFavoriteToggle: {
            if (!st.model_picker_open || hit.payload.empty()) return false;
            auto& favs = st.cfg.favorite_models;
            auto it = std::find(favs.begin(), favs.end(), hit.payload);
            if (it != favs.end()) favs.erase(it);
            else favs.push_back(hit.payload);
            (void)st.save_config();
            return true;
        }
        case HitKind::EffortSliderTrack: {
            if (!st.model_picker_open || ctx.effort_slider_rect.w <= 1.f) return false;
            const float t = chat::clampf((ev.pos.x - ctx.effort_slider_rect.x) / ctx.effort_slider_rect.w, 0.f, 1.f);
            const int idx = std::clamp(static_cast<int>(std::lround(t * (kEffortLevelCount - 1))), 0, kEffortLevelCount - 1);
            chat::model_picker_set_effort(ctx, kEffortLevels[idx]);
            ctx.dragging_effort_slider = true;
            return true;
        }
        case HitKind::AutoCompactToggle: {
            if (!st.model_picker_open) return false;
            const std::string harness = hit.payload.empty() ? "native" : hit.payload;
            HarnessSettings hs = st.cfg.effective_harness(harness);
            if (!hs.compaction_enabled) {
                hs.compaction_enabled = true;
                hs.auto_compact_mode = true;
                hs.compact_at = 0;
            } else if (hs.auto_compact_mode || hs.compact_at == 0) {
                hs.auto_compact_mode = false;
                hs.compact_at = 160000;
            } else {
                hs.compaction_enabled = false;
            }
            st.cfg.harness_settings[harness] = hs;
            (void)st.save_config();
            return true;
        }
        case HitKind::OrchestrationToggle:
            if (!st.model_picker_open) return false;
            chat::model_picker_toggle_orchestration(ctx);
            return true;
        case HitKind::OrchestrationRole:
            if (!st.model_picker_open) return false;
            ctx.model_picker.picking_role = hit.payload;
            chat::model_picker_select_tab(ctx, "");
            return true;
        case HitKind::OrchestrationClear:
            if (!st.model_picker_open) return false;
            st.cfg.set_subagent(hit.payload, {});
            st.save_and_apply_config();
            return true;
        case HitKind::ContextCompact:
            chat::run_slash_command(ctx, "compact");
            return true;
        case HitKind::QuestionOption:
            st.answer_question(hit.payload);
            return true;
        case HitKind::QuestionDismiss:
            st.answer_question("");
            return true;
        case HitKind::ComposerImageRemove:
            chat::composer_remove_image(ctx, hit.a);
            return true;
        case HitKind::ComposerImagePreview:
            if (hit.a < ctx.composer.images.size()) {
                ctx.image_preview.open = true;
                ctx.image_preview.gallery = ctx.composer.images;
                ctx.image_preview.index = hit.a;
                if (st.window) st.window->request_redraw();
            }
            return true;
        case HitKind::TranscriptImagePreview:
            if (rt && hit.a < rt->turns.size() && hit.b < rt->turns[hit.a].images.size()) {
                ctx.image_preview.open = true;
                ctx.image_preview.gallery = rt->turns[hit.a].images;
                ctx.image_preview.index = hit.b;
                if (st.window) st.window->request_redraw();
            }
            return true;
        case HitKind::ImagePreviewClose:
            ctx.image_preview = {};
            if (st.window) st.window->request_redraw();
            return true;
        case HitKind::ImagePreviewPrev:
            if (ctx.image_preview.gallery.size() > 1) {
                const size_t n = ctx.image_preview.gallery.size();
                ctx.image_preview.index = (ctx.image_preview.index + n - 1) % n;
                if (st.window) st.window->request_redraw();
            }
            return true;
        case HitKind::ImagePreviewNext:
            if (ctx.image_preview.gallery.size() > 1) {
                const size_t n = ctx.image_preview.gallery.size();
                ctx.image_preview.index = (ctx.image_preview.index + 1) % n;
                if (st.window) st.window->request_redraw();
            }
            return true;
        case HitKind::ComposerPanels:  // Synara: the button next to + toggles the Plan panel
        case HitKind::ComposerTasks:
            if (st.right_dock_open && st.right_tab == RightTab::Plan && hit.kind == HitKind::ComposerPanels) {
                st.right_dock_open = false;
            } else {
                st.right_tab = RightTab::Plan;
                st.right_dock_open = true;
            }
            return true;
        case HitKind::ComposerMic: {
            if (!st.window) return true;
            if (st.window->voice_recording_active()) {
                auto wav = st.window->stop_voice_recording();
                if (!wav.ok) {
                    st.push_toast(tr(st, "Recording empty", "音声が録音されませんでした"), wav.err, true);
                    return true;
                }
                ctx.voice_transcribing = true;
                auto sync = ctx.voice_sync;
                auto win = st.window;
                const std::string api_key = st.cfg.providers.count("openai")
                                                ? st.cfg.providers.at("openai").api_key
                                                : std::string();
                const std::filesystem::path wav_path = wav.value();
                std::thread([sync, win, wav_path, api_key]() {
                    std::string out_text;
                    std::string err_text;
                    // Offline whisper-cli first, else actionable error (keyed API upload handled if present).
                    auto whisper = Config::find_executable("whisper-cli");
                    if (whisper) {
                        const std::string cmd = "'" + whisper->string() + "' -nt -f '" + wav_path.string() + "' 2>/dev/null";
                        FILE* fp = ::popen(cmd.c_str(), "r");
                        if (fp) {
                            char buf[1024];
                            while (std::fgets(buf, sizeof(buf), fp)) out_text += buf;
                            ::pclose(fp);
                            out_text = chat::trim_copy(out_text);
                        }
                    } else if (!api_key.empty()) {
                        auto sq = [](std::string_view s) {
                            std::string r;
                            for (char ch : s) {
                                if (ch == '\'') r += "'\\''";
                                else r.push_back(ch);
                            }
                            return r;
                        };
                        // Use a temp header file (0600) so the API key never appears in argv.
                        const std::filesystem::path hdr = wav_path.parent_path() / "voice-hdr.tmp";
                        {
                            std::ofstream hf(hdr, std::ios::trunc);
                            hf << "Authorization: Bearer " << api_key << "\n";
                        }
                        ::chmod(hdr.c_str(), 0600);
                        const std::string cmd2 = "curl -sS -X POST https://api.openai.com/v1/audio/transcriptions "
                                                 "-H @'" + sq(hdr.string()) + "' "
                                                 "-F file=@'" + sq(wav_path.string()) + "' "
                                                 "-F model=whisper-1 -F response_format=text 2>/dev/null";
                        FILE* rf = ::popen(cmd2.c_str(), "r");
                        if (rf) {
                            char buf[1024];
                            while (std::fgets(buf, sizeof(buf), rf)) out_text += buf;
                            ::pclose(rf);
                            out_text = chat::trim_copy(out_text);
                        }
                        std::error_code hec;
                        std::filesystem::remove(hdr, hec);
                    } else {
                        err_text = "Install whisper-cli or configure an OpenAI API key for voice transcription";
                    }
                    std::error_code ec;
                    std::filesystem::remove(wav_path, ec);
                    if (sync->destroyed.load(std::memory_order_acquire)) return;
                    {
                        std::lock_guard<std::mutex> lk(sync->mu);
                        sync->text = std::move(out_text);
                        sync->error = std::move(err_text);
                    }
                    sync->ready.store(true, std::memory_order_release);
                    if (win) win->request_redraw();
                }).detach();
                return true;
            }
            const std::filesystem::path wav_out = home_dir() / "voice-tmp.wav";
            if (auto started = st.window->start_voice_recording(wav_out); started.ok) {
                st.push_toast(tr(st, "Listening…", "録音中…"),
                              tr(st, "Click the mic button again to transcribe",
                                 "マイクをもう一度押すと文字起こしします"));
            } else {
                st.push_toast(tr(st, "Microphone unavailable", "マイクを使用できません"),
                              started.err.empty()
                                  ? std::string(tr(st, "Grant Microphone permission in System Settings",
                                                   "システム設定でマイクの権限を許可してください"))
                                  : started.err,
                              true);
            }
            return true;
        }
        case HitKind::PermAllow:
            st.answer_permission(Decision::Allow);
            return true;
        case HitKind::PermAlways:
            st.answer_permission(Decision::Always);
            return true;
        case HitKind::PermDeny:
            st.answer_permission(Decision::Deny);
            return true;
        case HitKind::ModeButton:
            st.access_picker_open = !st.access_picker_open;
            if (st.access_picker_open) {
                st.model_picker_open = false;
                st.plus_menu_open = false;
            }
            return true;
        case HitKind::ModeSelect: {
            if (!st.access_picker_open) return false;
            static const PermissionMode kModes[] = {
                PermissionMode::Ask,
                PermissionMode::AutoApprove,
                PermissionMode::Full,
                PermissionMode::Plan,
                PermissionMode::ReadOnly,
            };
            if (hit.a < 5) st.set_active_mode(kModes[hit.a]);
            st.access_picker_open = false;
            return true;
        }
        case HitKind::ModelButton:
            st.model_picker_open = !st.model_picker_open;
            ctx.model_picker.handoff_on_select = false;
            ctx.model_picker.picking_role.clear();
            if (st.model_picker_open) {
                st.access_picker_open = false;
                st.plus_menu_open = false;
                chat::model_picker_select_tab(ctx, "");  // reopen on the active model's tab
                ctx.model_picker.sync->dirty = true;     // pick up models cached by recent runs
            }
            return true;
        case HitKind::ModelSelect:
            if (!st.model_picker_open) return false;
            chat::model_picker_choose(ctx, hit.payload);
            return true;
        case HitKind::PickerTab:
            if (!st.model_picker_open) return false;
            chat::model_picker_select_tab(ctx, hit.payload);
            return true;
        case HitKind::PickerTabScroll: {
            if (!st.model_picker_open) return false;
            const float step = 84.f;
            if (hit.a == 0) ctx.model_picker.tab_scroll -= step;
            else ctx.model_picker.tab_scroll += step;
            ctx.model_picker.tab_scroll =
                chat::clampf(ctx.model_picker.tab_scroll, 0.f, ctx.model_picker.tab_max_scroll);
            return true;
        }
        case HitKind::EffortSelect: {
            if (!st.model_picker_open) return false;
            if (hit.payload.empty()) chat::model_picker_set_effort(ctx, std::nullopt);
            else chat::model_picker_set_effort(ctx, hit.payload);
            st.save_and_apply_config();
            return true;
        }
        case HitKind::EffortBarClick: {
            // Direct click on the effort meter in the control bar.
            if (hit.a < kEffortLevelCount) {
                st.set_active_effort(kEffortLevels[hit.a]);
                (void)st.save_config();
            }
            return true;
        }
        case HitKind::AtSelect:
            if (!ctx.composer.at_open) return false;
            chat::composer_accept_at(ctx, hit.payload);
            return true;
        case HitKind::SlashSelect:
            if (!ctx.composer.slash_open) return false;
            chat::composer_accept_slash(ctx, hit.a);
            return true;
        case HitKind::QueuedSteer:
        case HitKind::QueuedEdit:
        case HitKind::QueuedDelete: {
            // Guard against stale frames: the queue may have changed since
            // these hit regions were recorded (e.g. the running turn drained
            // it), which would shift the item indices.
            auto qrt = st.active_runtime();
            if (!qrt || !qrt->agent) return true;
            const auto queued = qrt->agent->queued_turns();
            if (static_cast<size_t>(hit.a) >= queued.size() || queued[hit.a] != hit.payload) {
                return true;
            }
            if (hit.kind == HitKind::QueuedSteer) {
                steer_queued(st, hit.a);
            } else if (hit.kind == HitKind::QueuedEdit) {
                if (auto turn = edit_queued(st, hit.a)) {
                    chat::composer_apply_queued_edit(ctx, *turn);
                    st.push_toast("Recalled queued message", "Edit and press Enter to resend",
                                  false);
                }
            } else {
                delete_queued(st, hit.a);
            }
            return true;
        }
        case HitKind::QueuedResume: {
            // Strip-header "Resume" (paused queue): send the oldest queued
            // message now — the same action as the Ctrl+Enter shortcut.
            // Stale-frame guard: the queue may have drained or changed since
            // this frame was rendered.
            auto qrt = st.active_runtime();
            if (!qrt || !qrt->agent) return true;
            const auto queued = qrt->agent->queued_turns();
            if (queued.empty() || queued.front() != hit.payload) return true;
            send_oldest_queued(st);
            return true;
        }
        case HitKind::ErrorBoxHover:
            // Hover probe for the last error annotation's recovery buttons:
            // never consumes clicks, so the error box body keeps its existing
            // click-through behavior (unfocus composer, dismiss popovers).
            return false;
        case HitKind::ErrorRecall: {
            // Stale-frame guard: re-resolve the live recovery target and
            // require the same error turn + prompt text this frame rendered.
            const chat::ErrorRecoveryTarget target = chat::find_last_error_recovery(st);
            if (!rt || target.error_turn != hit.a || target.error_turn >= rt->turns.size()) return true;
            if (target.user_turn != std::string::npos && !target.anchor_valid) {
                st.push_toast("Edit & resend unavailable",
                              "The failed turn is anchored to a synthetic conversation summary; "
                              "draft and transcript unchanged",
                              true);
                return true;
            }
            if (target.user_turn == std::string::npos || target.user_turn >= rt->turns.size()) return true;
            const std::string& prompt = rt->turns[target.user_turn].text;
            if (prompt != hit.payload) return true;
            // Mirror the Alt+Up recall: never clobber an in-progress draft.
            chat::ComposerState& c = ctx.composer;
            if (!chat::trim_copy(c.text).empty() || !c.images.empty() ||
                c.has_live_draft_recall()) {
                st.push_toast("Draft in progress",
                              "Clear the draft before recalling the failed prompt", true);
                return true;
            }
            c.text = prompt;
            c.cursor = c.text.size();
            c.clear_selection();
            c.clear_history_recall();
            c.focused = true;
            st.push_toast("Draft recalled", "Edit and press Enter to resend", false);
            return true;
        }
        case HitKind::ErrorCopy: {
            // Stale-frame guard, same shape as ErrorRecall.
            const chat::ErrorRecoveryTarget target = chat::find_last_error_recovery(st);
            if (!rt || target.error_turn != hit.a || target.error_turn >= rt->turns.size()) return true;
            const std::string& err = rt->turns[target.error_turn].error;
            if (err != hit.payload) return true;
            if (st.window) st.window->clipboard_set(err);
            st.push_toast("Error copied");
            return true;
        }
        case HitKind::ErrorRetry: {
            // Stale-frame guard, same shape as ErrorRecall: re-resolve the
            // live recovery target and require the same error turn + prompt
            // text this frame rendered.
            const chat::ErrorRecoveryTarget target = chat::find_last_error_recovery(st);
            if (!rt || target.error_turn != hit.a || target.error_turn >= rt->turns.size()) return true;
            if (target.user_turn != std::string::npos && !target.anchor_valid) {
                st.push_toast("Retry unavailable",
                              "The failed turn is anchored to a synthetic conversation summary; "
                              "no messages were changed",
                              true);
                return true;
            }
            if (target.user_turn == std::string::npos || target.user_turn >= rt->turns.size()) return true;
            if (rt->turns[target.user_turn].text != hit.payload) return true;
            // True retry: rewind + resend through the existing send path.
            // Unlike ErrorRecall this never touches the composer draft.
            if (retry_failed_turn(st, st.active_session_id)) {
                // The transcript was truncated and a fresh turn started:
                // drop the hover state so buttons reappear only under the
                // pointer on a later MouseMove, never from stale state.
                ctx.hovered_error_turn = -1;
                ctx.hovered_error_action = -1;
            }
            return true;
        }
        case HitKind::ErrorContinue: {
            if (rt && rt->running) return true;
            bool has_goal = false;
            if (st.route == RouteKind::Thread && !st.active_session_id.empty() &&
                !st.is_ephemeral_draft(st.active_session_id)) {
                for (const auto& m : st.sessions) {
                    if (m.id == st.active_session_id && m.goal.has_value()) {
                        has_goal = true;
                        break;
                    }
                }
            }
            if (has_goal) {
                (void)st.control_active_goal("resume");
            } else {
                auto has_ja_chars = [](std::string_view s) {
                    for (size_t i = 0; i + 2 < s.size(); ++i) {
                        const unsigned char b0 = static_cast<unsigned char>(s[i]);
                        if (b0 < 0xE0 || b0 > 0xEF) continue;
                        const unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
                        const unsigned char b2 = static_cast<unsigned char>(s[i + 2]);
                        if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80) continue;
                        const uint32_t cp = ((b0 & 0x0Fu) << 12) | ((b1 & 0x3Fu) << 6) | (b2 & 0x3Fu);
                        if ((cp >= 0x3040u && cp <= 0x30FFu) || (cp >= 0x4E00u && cp <= 0x9FFFu)) {
                            return true;
                        }
                    }
                    return false;
                };
                bool use_ja = is_ja(st);
                if (rt) {
                    for (auto it = rt->turns.rbegin(); it != rt->turns.rend(); ++it) {
                        if (it->kind == TranscriptTurn::Kind::User && !it->text.empty()) {
                            use_ja = has_ja_chars(it->text);
                            break;
                        }
                    }
                }
                (void)st.send_user_prompt(use_ja ? "前回の続きから進めてください。"
                                                 : "Continue from where you left off.");
            }
            return true;
        }
        case HitKind::ErrorChangeModel:
            st.model_picker_open = true;
            st.access_picker_open = false;
            st.plus_menu_open = false;
            ctx.model_picker.handoff_on_select = true;
            chat::model_picker_select_tab(ctx, "");
            ctx.model_picker.sync->dirty = true;
            return true;
        case HitKind::None:
            return false;
    }
    return false;
}

}  // namespace

struct ChatView::Impl {
    explicit Impl(AppState& s) : ctx(s) {}
    chat::ChatCtx ctx;
};

ChatView::ChatView(AppState& state) : impl_(std::make_unique<Impl>(state)) {}
ChatView::~ChatView() = default;

ChatView::AccessibilitySnapshot ChatView::accessibility_snapshot() const {
    const chat::ChatCtx& ctx = impl_->ctx;
    AccessibilitySnapshot snapshot;
    snapshot.state = &ctx.state;
    snapshot.tray_rect = ctx.tray_rect;
    snapshot.composer_rect = ctx.composer_rect;
    snapshot.composer_block_top = ctx.composer_block_top;
    snapshot.composer.text = ctx.composer.text;
    snapshot.composer.focused = ctx.composer.focused;
    snapshot.composer.has_images = !ctx.composer.images.empty();
    snapshot.composer.chips_h = ctx.composer.chips_h;
    snapshot.composer.ime_active = ctx.composer.ime_active;
    snapshot.composer.has_marked_text = !ctx.composer.marked.empty();
    snapshot.composer.at_open = ctx.composer.at_open;
    snapshot.composer.slash_open = ctx.composer.slash_open;
    snapshot.composer.line_h = ctx.composer.line_h;
    snapshot.composer.text_x = ctx.composer.text_x;
    snapshot.composer.text_y = ctx.composer.text_y;
    snapshot.composer.text_w = ctx.composer.text_w;
    snapshot.composer.view_h = ctx.composer.view_h;
    snapshot.composer.content_h = ctx.composer.content_h;
    snapshot.composer.scroll = ctx.composer.scroll;
    snapshot.composer_text_frame = Rect{
        ctx.composer.text_x - 2.f,
        ctx.composer.text_y,
        ctx.composer.text_w + 4.f,
        ctx.composer.view_h};
    snapshot.composer_text_hit_current = std::any_of(
        ctx.hits.begin(), ctx.hits.end(), [&](const chat::HitRegion& hit) {
            return hit.kind == chat::HitKind::ComposerArea &&
                   hit.rect == snapshot.composer_text_frame;
        });

    const auto last_hit = [&](chat::HitKind kind) -> std::optional<Rect> {
        for (auto it = ctx.hits.rbegin(); it != ctx.hits.rend(); ++it) {
            if (it->kind == kind) return it->rect;
        }
        return std::nullopt;
    };
    snapshot.attach_hit = last_hit(chat::HitKind::ComposerAttach);
    snapshot.send_hit = last_hit(chat::HitKind::ComposerSend);
    snapshot.stop_hit = last_hit(chat::HitKind::ComposerStop);
    snapshot.queued_preview_empty = ctx.queued_preview.empty();
    return snapshot;
}

void ChatView::render(IRenderer& r, Rect bounds) {
    chat::ChatCtx& ctx = impl_->ctx;
    ctx.hits.clear();
    ctx.code_views.clear();
    ctx.anim_t = r.animation_time();
    ctx.renderer = &r;  // event handlers hit-test text through this

    // Drain any completed voice transcription on the UI thread.
    if (ctx.voice_sync->ready.exchange(false, std::memory_order_acquire)) {
        ctx.voice_transcribing = false;
        std::string vtext;
        std::string verr;
        {
            std::lock_guard<std::mutex> lk(ctx.voice_sync->mu);
            vtext = std::move(ctx.voice_sync->text);
            verr = std::move(ctx.voice_sync->error);
        }
        if (!vtext.empty()) {
            ctx.composer.focused = true;
            chat::composer_insert_text(ctx, vtext);
        } else if (!verr.empty()) {
            ctx.state.push_toast(tr(ctx.state, "Voice transcription unavailable", "音声文字起こしを利用できません"),
                                 verr, true);
        }
    }

    // Drain cross-pane composer handoffs (diff review comments, terminal selection, browser screenshot).
    if (ctx.state.pending_composer_insert && !ctx.state.pending_composer_insert->empty()) {
        std::string ins = std::move(*ctx.state.pending_composer_insert);
        ctx.state.pending_composer_insert.reset();
        if (!ctx.composer.text.empty() && ctx.composer.text.back() != '\n') {
            ins.insert(ins.begin(), '\n');
        }
        ctx.composer.focused = true;
        chat::composer_insert_text(ctx, ins);
    }
    if (!ctx.state.pending_composer_images.empty()) {
        auto imgs = std::move(ctx.state.pending_composer_images);
        ctx.state.pending_composer_images.clear();
        for (auto& img : imgs) {
            chat::composer_add_image(ctx, std::move(img));
        }
    }

    // Session switch: persist old composer draft & restore new session's draft.
    if (ctx.layout_session != ctx.state.active_session_id) {
        const std::string old_sid = ctx.layout_session;
        if (!old_sid.empty()) {
            ctx.drafts_by_session[old_sid] = ctx.composer.text;
            if (!ctx.state.is_ephemeral_draft(old_sid) &&
                !ctx.state.is_temporary_draft(old_sid)) {
                for (auto& m : ctx.state.sessions) {
                    if (m.id == old_sid && m.draft != ctx.composer.text) {
                        m.draft = ctx.composer.text;
                        (void)ctx.state.save_session_meta(m);
                        break;
                    }
                }
            }
        }
        if (ctx.composer.text.empty()) {
            ctx.drafts_by_session.erase(ctx.layout_session);
        }
        ctx.layout_session = ctx.state.active_session_id;
        std::string next_draft;
        if (auto it = ctx.drafts_by_session.find(ctx.layout_session);
            it != ctx.drafts_by_session.end()) {
            next_draft = it->second;
        } else if (!ctx.layout_session.empty()) {
            for (const auto& m : ctx.state.sessions) {
                if (m.id == ctx.layout_session) {
                    next_draft = m.draft;
                    break;
                }
            }
        }
        ctx.composer.text = next_draft;
        ctx.composer.cursor = ctx.composer.text.size();
        ctx.composer.clear_selection();
        ctx.composer.marked.clear();
        ctx.composer.ime_active = false;
        if (ctx.state.window) ctx.state.window->discard_ime_marked_text();
        ctx.composer.scroll = 0.f;
        ctx.composer.at_open = false;
        ctx.composer.slash_open = false;
        ctx.composer.clear_history_recall();
        ctx.turn_layouts.clear();
        ctx.turn_layouts.shrink_to_fit();
        ctx.turn_tops.clear();
        ctx.turn_tops.shrink_to_fit();
        ctx.hits.clear();
        ctx.hits.shrink_to_fit();
        ctx.code_views.clear();
        ctx.code_views.shrink_to_fit();
        ctx.scroll_y = 0.f;
        ctx.stick_bottom = true;
        ctx.glide.active = false;
        ctx.last_user_turn = ctx.anchor_turn = std::string::npos;
        ctx.expanded_user.clear();
        ctx.code_scroll.clear();
        ctx.find = {};
        ctx.expanded_outputs.clear();
        ctx.expanded_file_diffs.clear();
        ctx.file_diff_cache.clear();
        ctx.copied_hash = 0;
        ctx.copied_until_t = -1.f;
        ctx.model_picker.scroll = 0.f;
        ctx.hovered_queue_action = -1;
        ctx.hovered_error_turn = -1;
        ctx.hovered_error_action = -1;
        ctx.dragging_effort_slider = false;
        ctx.image_preview = {};
        ctx.hovered_work_rect = {};
        ctx.hovered_work_tooltip.clear();
        ctx.editing_user_turn = std::string::npos;
        ctx.editing_backup_text.clear();
        ctx.editing_backup_images.clear();
        chat::transcript_clear_selection(ctx);
    }

    // Bottom block first: the transcript viewport is whatever remains above it.
    chat::layout_composer(r, ctx, bounds);
    Rect area{bounds.x, bounds.y, bounds.w,
              std::max(0.f, ctx.composer_block_top - bounds.y - 8.f)};
    chat::render_transcript(r, ctx, area);
    chat::render_composer(r, ctx, bounds);
}

void ChatView::render_overlays(IRenderer& r, Rect bounds) {
    chat::ChatCtx& ctx = impl_->ctx;
    ctx.anim_t = r.animation_time();
    chat::render_composer_overlays(r, ctx, bounds);
    ctx.model_picker_appear.sync(ctx.state.model_picker_open);
    if (ctx.state.model_picker_open) chat::render_model_picker(r, ctx, bounds);
    ctx.mode_menu_appear.sync(ctx.state.access_picker_open);
    if (ctx.state.access_picker_open) chat::render_mode_menu(r, ctx, bounds);
    chat::render_image_preview_overlay(r, ctx, bounds);
}

bool ChatView::handle_event(const InputEvent& ev, Rect bounds) {
    chat::ChatCtx& ctx = impl_->ctx;

    switch (ev.type) {
        case InputEvent::Type::MouseMove: {
            ctx.mouse = ev.pos;
            if (ctx.dragging_effort_slider && ctx.effort_slider_rect.w > 1.f) {
                const float t = chat::clampf((ev.pos.x - ctx.effort_slider_rect.x) / ctx.effort_slider_rect.w, 0.f, 1.f);
                const int idx = std::clamp(static_cast<int>(std::lround(t * (kEffortLevelCount - 1))), 0, kEffortLevelCount - 1);
                chat::model_picker_set_effort(ctx, kEffortLevels[idx]);
                if (ctx.state.window) ctx.state.window->request_redraw();
                return true;
            }
            if (ctx.composer.drag_selecting) {
                chat::composer_drag_to(ctx, ev.pos);
                if (ctx.state.window) ctx.state.window->request_redraw();
                return true;
            }
            if (ctx.transcript_selecting) {
                if (auto pt = chat::transcript_hit_test(ctx, ev.pos,
                                                        &ctx.transcript_sel_focus_rect)) {
                    ctx.transcript_sel_focus = *pt;
                    ctx.transcript_has_selection = !(ctx.transcript_sel_anchor == *pt);
                    if (ctx.state.window) ctx.state.window->request_redraw();
                }
                return true;
            }
            if (ctx.state.window && bounds.contains(ev.pos)) {
                CursorStyle cur = CursorStyle::Arrow;
                int hovered_bar = -1;
                int hovered_q = -1;
                int hovered_err_turn = -1;
                int hovered_err_action = -1;
                int hovered_idx = -1;
                for (auto it = ctx.hits.rbegin(); it != ctx.hits.rend(); ++it) {
                    if (it->rect.contains(ev.pos)) {
                        hovered_idx = static_cast<int>(std::distance(it, ctx.hits.rend()) - 1);
                        if (it->kind == chat::HitKind::ComposerArea ||
                            it->kind == chat::HitKind::FindField) {
                            cur = CursorStyle::IBeam;
                        } else if (it->kind == chat::HitKind::ErrorBoxHover) {
                            // Probe only: the error box body is not clickable.
                            cur = CursorStyle::Arrow;
                        } else {
                            cur = CursorStyle::PointingHand;
                        }
                        if (it->kind == chat::HitKind::EffortBarClick) {
                            hovered_bar = static_cast<int>(it->a);
                        }
                        if (it->kind == chat::HitKind::QueuedSteer) {
                            hovered_q = static_cast<int>(it->a) * 3;
                        } else if (it->kind == chat::HitKind::QueuedEdit) {
                            hovered_q = static_cast<int>(it->a) * 3 + 1;
                        } else if (it->kind == chat::HitKind::QueuedDelete) {
                            hovered_q = static_cast<int>(it->a) * 3 + 2;
                        } else if (it->kind == chat::HitKind::QueuedResume) {
                            hovered_q = chat::kQueueHoverResume;
                        }
                        if (it->kind == chat::HitKind::ModelSelect &&
                            ctx.model_picker.active != it->a) {
                            ctx.model_picker.active = it->a;
                            ctx.state.window->request_redraw();
                        }
                        if (it->kind == chat::HitKind::ErrorBoxHover) {
                            hovered_err_turn = static_cast<int>(it->a);
                        } else if (it->kind == chat::HitKind::ErrorRecall) {
                            hovered_err_turn = static_cast<int>(it->a);
                            hovered_err_action = static_cast<int>(it->a) * 5;
                        } else if (it->kind == chat::HitKind::ErrorCopy) {
                            hovered_err_turn = static_cast<int>(it->a);
                            hovered_err_action = static_cast<int>(it->a) * 5 + 1;
                        } else if (it->kind == chat::HitKind::ErrorRetry) {
                            hovered_err_turn = static_cast<int>(it->a);
                            hovered_err_action = static_cast<int>(it->a) * 5 + 2;
                        } else if (it->kind == chat::HitKind::ErrorContinue) {
                            hovered_err_turn = static_cast<int>(it->a);
                            hovered_err_action = static_cast<int>(it->a) * 5 + 3;
                        } else if (it->kind == chat::HitKind::ErrorChangeModel) {
                            hovered_err_turn = static_cast<int>(it->a);
                            hovered_err_action = static_cast<int>(it->a) * 5 + 4;
                        }
                        break;
                    }
                }
                if (hovered_idx != ctx.hovered_hit_index) {
                    ctx.hovered_hit_index = hovered_idx;
                    if (ctx.state.window) ctx.state.window->request_redraw();
                }
                if (hovered_bar != ctx.hovered_effort_bar) {
                    ctx.hovered_effort_bar = hovered_bar;
                    if (ctx.state.window) ctx.state.window->request_redraw();
                }
                if (hovered_q != ctx.hovered_queue_action) {
                    ctx.hovered_queue_action = hovered_q;
                    if (ctx.state.window) ctx.state.window->request_redraw();
                }
                if (hovered_err_turn != ctx.hovered_error_turn ||
                    hovered_err_action != ctx.hovered_error_action) {
                    ctx.hovered_error_turn = hovered_err_turn;
                    ctx.hovered_error_action = hovered_err_action;
                    if (ctx.state.window) ctx.state.window->request_redraw();
                }
                ctx.state.window->set_cursor(cur);
            }
            return false;
        }
        case InputEvent::Type::MouseDown: {
            if (ev.button != 0) return false;
            if (ctx.image_preview.open) {
                for (auto it = ctx.hits.rbegin(); it != ctx.hits.rend(); ++it) {
                    if (!it->rect.contains(ev.pos)) continue;
                    if (it->kind == chat::HitKind::ImagePreviewClose ||
                        it->kind == chat::HitKind::ImagePreviewPrev ||
                        it->kind == chat::HitKind::ImagePreviewNext) {
                        (void)dispatch_hit(ctx, *it, ev);
                        return true;
                    }
                }
                if (!ctx.image_preview_card_rect.contains(ev.pos)) {
                    ctx.image_preview = {};
                    if (ctx.state.window) ctx.state.window->request_redraw();
                }
                return true;
            }
            // A new click re-evaluates any in-progress drag selection. Clicks
            // on the floating selection menu keep the selection alive so the
            // menu's actions can read it.
            ctx.composer.drag_selecting = false;
            ctx.find.focused = false;
            if (!ctx.sel_menu_rect.contains(ev.pos)) chat::transcript_clear_selection(ctx);
            // A click outside an open popover dismisses it and still reaches what is under it, so
            // typing never lands in a popover left open. Toggle buttons close their own.
            bool dismissed = false;
            auto dismiss = [&](bool& open, const Rect& popover, const Rect& toggle) {
                if (!open || popover.contains(ev.pos) || toggle.contains(ev.pos)) return false;
                open = false;
                dismissed = true;
                return true;
            };
            if (dismiss(ctx.state.model_picker_open, ctx.model_picker_rect, ctx.model_button_rect))
                ctx.model_picker.handoff_on_select = false;
            dismiss(ctx.state.access_picker_open, ctx.mode_menu_rect, ctx.mode_button_rect);
            dismiss(ctx.state.plus_menu_open, ctx.plus_menu_rect,
                    ctx.composer.branch_menu.empty() ? ctx.plus_button_rect : ctx.project_context_rect);
            for (auto it = ctx.hits.rbegin(); it != ctx.hits.rend(); ++it) {
                if (!it->rect.contains(ev.pos)) continue;
                if (dispatch_hit(ctx, *it, ev)) return true;
            }
            if (dismissed) return true;
            if (ctx.composer.at_open || ctx.composer.slash_open) {
                ctx.composer.at_open = false;
                ctx.composer.slash_open = false;
                return true;
            }
            if (ctx.transcript_rect.contains(ev.pos)) {
                ctx.composer.focused = false;
                ctx.composer.marked.clear();
                ctx.composer.ime_active = false;
                if (ctx.state.window) ctx.state.window->discard_ime_marked_text();
                if (ev.click_count >= 2) {
                    chat::transcript_select_word(ctx, ev.pos, ev.click_count >= 3);
                    return true;
                }
                if (ev.button == 0) {
                    if (auto pt = chat::transcript_hit_test(ctx, ev.pos,
                                                            &ctx.transcript_sel_focus_rect)) {
                        ctx.transcript_selecting = true;
                        ctx.transcript_sel_anchor = *pt;
                        ctx.transcript_sel_focus = *pt;
                        ctx.transcript_has_selection = false;
                        ctx.transcript_sel_session = ctx.layout_session;
                        if (ctx.state.window) ctx.state.window->request_redraw();
                        return true;
                    }
                }
            }
            return false;
        }
        case InputEvent::Type::MouseUp: {
            bool was = false;
            if (ctx.dragging_effort_slider) {
                ctx.dragging_effort_slider = false;
                ctx.state.save_and_apply_config();
                was = true;
            }
            if (ctx.composer.drag_selecting) {
                chat::composer_drag_end(ctx);
                was = true;
            }
            if (ctx.transcript_selecting) {
                ctx.transcript_selecting = false;
                was = true;
            }
            return was;
        }
        case InputEvent::Type::Scroll: {
            if (ctx.image_preview.open) return true;
            // Convention: delta.y > 0 scrolls toward the top (macOS natural).
            if (ctx.state.model_picker_open && ctx.model_picker_rect.contains(ev.pos)) {
                if (ctx.model_picker.tab_max_scroll > 0.f &&
                    ctx.model_picker.tab_bar_rect.contains(ev.pos)) {
                    const float d = std::abs(ev.delta.x) > 0.5f ? ev.delta.x : ev.delta.y;
                    ctx.model_picker.tab_scroll =
                        chat::clampf(ctx.model_picker.tab_scroll - d, 0.f,
                                     ctx.model_picker.tab_max_scroll);
                    return true;
                }
                ctx.model_picker.scroll -= ev.delta.y;
                return true;
            }
            if (std::abs(ev.delta.x) > std::abs(ev.delta.y)) {
                for (const chat::CodeView& v : ctx.code_views) {
                    if (!v.rect.contains(ev.pos)) continue;
                    float& x = ctx.code_scroll[v.key];
                    x = chat::clampf(x - ev.delta.x, 0.f, v.max_scroll);
                    return true;
                }
            }
            if (ctx.transcript_rect.contains(ev.pos)) {
                ctx.glide.active = false;
                const float max_scroll = std::max(0.f, ctx.content_h - ctx.transcript_rect.h);
                ctx.scroll_y = chat::clampf(ctx.scroll_y - ev.delta.y, 0.f, max_scroll);
                ctx.stick_bottom = ctx.scroll_y >= max_scroll - 2.f;
                ctx.transcript_sel_focus_rect = Rect{};  // hide the floating menu on scroll
                return true;
            }
            if (ctx.composer_rect.contains(ev.pos)) {
                chat::ComposerState& c = ctx.composer;
                const float max_scroll = std::max(0.f, c.content_h - c.view_h);
                if (max_scroll > 0.f) {
                    c.scroll = chat::clampf(c.scroll - ev.delta.y, 0.f, max_scroll);
                    return true;
                }
            }
            return false;
        }
        case InputEvent::Type::KeyDown: {
            if (ctx.image_preview.open) {
                if (ev.key == KeyCode::Escape) {
                    ctx.image_preview = {};
                    if (ctx.state.window) ctx.state.window->request_redraw();
                } else if (ev.key == KeyCode::Left && ctx.image_preview.gallery.size() > 1) {
                    const size_t n = ctx.image_preview.gallery.size();
                    ctx.image_preview.index = (ctx.image_preview.index + n - 1) % n;
                    if (ctx.state.window) ctx.state.window->request_redraw();
                } else if (ev.key == KeyCode::Right && ctx.image_preview.gallery.size() > 1) {
                    const size_t n = ctx.image_preview.gallery.size();
                    ctx.image_preview.index = (ctx.image_preview.index + 1) % n;
                    if (ctx.state.window) ctx.state.window->request_redraw();
                }
                return true;
            }
            // A key press ends any armed drag (the button may have been
            // released over a region that consumed the MouseUp).
            ctx.composer.drag_selecting = false;
            ctx.transcript_selecting = false;
            if (ctx.state.model_picker_open) return chat::model_picker_handle_key(ctx, ev);
            if (ev.key == KeyCode::Escape) {
                if (ctx.state.plus_menu_open) {
                    ctx.state.plus_menu_open = false;
                    return true;
                }
                if (ctx.state.access_picker_open) {
                    ctx.state.access_picker_open = false;
                    return true;
                }
                if (ctx.editing_user_turn != std::string::npos) {
                    ctx.composer.text = std::move(ctx.editing_backup_text);
                    ctx.composer.images = std::move(ctx.editing_backup_images);
                    ctx.editing_backup_text.clear();
                    ctx.editing_backup_images.clear();
                    ctx.composer.cursor = ctx.composer.text.size();
                    ctx.composer.clear_selection();
                    ctx.editing_user_turn = std::string::npos;
                    return true;
                }
            }
            const bool cmd_char = ev.mods.cmd && !ev.mods.alt && ev.key == KeyCode::Char;
            if (cmd_char && ev.codepoint == 'f' && !ctx.turn_layouts.empty()) {
                chat::find_open(ctx);
                return true;
            }
            if (ctx.find.open) {
                if (cmd_char && ev.codepoint == 'g') {
                    chat::find_step(ctx, ev.mods.shift ? -1 : 1);
                    return true;
                }
                if (ctx.find.focused && !ctx.composer.focused && chat::find_handle_key(ctx, ev)) return true;
            }
            if (ev.key == KeyCode::PageUp || ev.key == KeyCode::PageDown) {
                const float page = ctx.transcript_rect.h * 0.9f;
                chat::transcript_glide_to(ctx, std::max(0.f, ctx.scroll_y + (ev.key == KeyCode::PageUp ? -page : page)));
                return true;
            }
            if (!ctx.composer.focused && (ev.key == KeyCode::Home || ev.key == KeyCode::End)) {
                chat::transcript_glide_to(ctx, ev.key == KeyCode::Home ? 0.f : -1.f);
                return true;
            }
            // Ctrl+Enter: "send oldest queued message now" from anywhere in
            // the chat view, even when the composer is NOT focused (while it
            // IS focused the same binding lives in composer_handle_key, so
            // popup/IME handling keeps priority there). Binding choice: t3code's
            // macOS Cmd+Shift+Enter is already "steer the draft" in GreenCode,
            // so this uses t3code's primary Ctrl+Enter binding.
            if (!ctx.composer.focused && ev.key == KeyCode::Enter && ev.mods.ctrl &&
                !ev.mods.cmd && !ev.mods.alt && !ev.mods.shift) {
                (void)send_oldest_queued(ctx.state);
                return true;
            }
            if (ctx.transcript_has_selection) {
                const bool cmd = ev.mods.cmd && !ev.mods.alt;
                // Quote the selection into the composer (Synara/t3code-style
                // citation): Shift+Cmd+C or Cmd+L.
                if (cmd && ev.key == KeyCode::Char &&
                    ((ev.mods.shift && ev.codepoint == 'c') ||
                     (!ev.mods.shift && ev.codepoint == 'l'))) {
                    chat::quote_selection_into_composer(ctx);
                    return true;
                }
                if (!ctx.composer.focused) {
                    if (cmd && !ev.mods.shift && ev.key == KeyCode::Char && ev.codepoint == 'c') {
                        const std::string text = chat::transcript_selected_text(ctx);
                        if (!text.empty() && ctx.state.window) {
                            ctx.state.window->clipboard_set(text);
                            ctx.state.push_toast("Copied to clipboard");
                        }
                        return true;
                    }
                    if (ev.key == KeyCode::Escape) {
                        chat::transcript_clear_selection(ctx);
                        if (ctx.state.window) ctx.state.window->request_redraw();
                        return true;
                    }
                }
            }
            if (!ctx.composer.focused) return false;
            return chat::composer_handle_key(ctx, ev);
        }
        case InputEvent::Type::TextInput:
        case InputEvent::Type::ImeMarkedText:
        case InputEvent::Type::ImeUnmark:
            if (ctx.image_preview.open) return true;
            if (ctx.state.model_picker_open) {
                chat::model_picker_handle_text(ctx, ev);
                return true;
            }
            if (ctx.find.open && ctx.find.focused && !ctx.composer.focused) {
                chat::find_handle_text(ctx, ev);
                return true;
            }
            // Typing while transcript text is selected starts a citation: the
            // selection is quoted into the composer and the typed text becomes
            // the start of the comment (t3code's cite-by-typing).
            if (ev.type == InputEvent::Type::TextInput && !ctx.composer.focused &&
                ctx.transcript_has_selection && !ev.text.empty()) {
                if (chat::quote_selection_into_composer(ctx)) {
                    chat::composer_insert_text(ctx, ev.text);
                    return true;
                }
            }
            return chat::composer_handle_text(ctx, ev);
        case InputEvent::Type::FileDrop: {
            bool any = false;
            for (const std::string& path : ev.dropped_paths) {
                if (path.empty()) continue;
                chat::composer_attach_file(ctx, path);
                any = true;
            }
            if (any) ctx.composer.focused = true;
            return any;
        }
        default:
            return false;
    }
}

void ChatView::focus_composer() {
    impl_->ctx.composer.focused = true;
}

void ChatView::blur_composer() {
    impl_->ctx.composer.focused = false;
}

void ChatView::insert_text_into_composer(std::string_view text) {
    chat::ChatCtx& ctx = impl_->ctx;
    ctx.composer.focused = true;
    chat::composer_insert_text(ctx, text);
}

void ChatView::append_text_to_composer(std::string_view text) {
    // Existing append helper: nonempty drafts gain a new line rather than
    // having their text or selection replaced.
    chat::composer_apply_queued_edit(impl_->ctx, std::string(text));
}

SideChatDeliveryResult side_chat_deliver_composer_request(AppState& st, ChatView& chat) {
    auto request = side_chat_take_composer_request(st);
    if (!request) return SideChatDeliveryResult::None;
    if (!side_chat_composer_request_valid(st, *request)) {
        st.push_toast("Bring back refused",
                      "The side chat or parent changed before composer delivery", true);
        return SideChatDeliveryResult::Refused;
    }
    // Mark before appending so even a repeated/stale delivery path cannot add
    // the same operation's quote twice. Refusals before this point stay retryable.
    if (!side_chat_mark_composer_delivered(st, *request)) {
        st.push_toast("Bring back refused",
                      "This side-chat answer was already delivered or changed", true);
        return SideChatDeliveryResult::Refused;
    }
    chat.append_text_to_composer(request->composer_text);
    chat.focus_composer();
    return SideChatDeliveryResult::Delivered;
}

}  // namespace greencode::ui
