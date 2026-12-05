#include "network_drive_ui.h"
#include "network_drive_login.h"
#include "app_internal.h"
#include "app_state.h"

#include "../ui/form_dialog.h"
#include "../common/json_value.h"
#include "../common/localization.h"

#include <memory>
#include <string>
#include <vector>

namespace pulse {
namespace {
using I = l10n::StringId;

std::string Utf8(const std::wstring& text) { return json::Utf8(text); }

// 添加 / 编辑 one drive. 编辑 keeps the saved password unless the box is typed
// into; adding with an empty box means "the Windows sign-in name".
// `add_error` is a message for the top of the form: the previous attempt was
// rejected (a share path is required), so the dialog reopens with the text
// still in it instead of closing on nothing. `keep_password` carries what was
// typed back into the box so it does not have to be entered again.
bool ShowDriveForm(AppState& s, size_t index, std::wstring add_error = {},
                   app::NetworkDriveEntry keep = {}, std::wstring keep_password = {}) {
    const HWND owner = s.hwnd;
    const AppState* identity = &s;
    auto& store = app::NetworkDriveStore::Instance();
    app::NetworkDriveEntry draft;
    const bool editing = index != SIZE_MAX;
    if (editing) {
        const auto entries = store.Entries();
        if (index >= entries.size()) return false;
        draft = entries[index];
    }
    if (!keep.address.empty()) draft = keep;  // re-opened after a rejected attempt
    const bool has_password = editing && !store.PasswordFor(draft.address).empty() &&
        keep_password.empty();

    auto dialog = std::make_shared<ui::FormDialog>();
    ui::FormDialogSpec spec;
    spec.title = l10n::Get(editing ? I::SettingsNetworkDriveEdit : I::SettingsNetworkDriveAdd);
    spec.message = add_error.empty()
        ? l10n::Get(editing ? I::SettingsNetworkDriveEditDesc : I::SettingsNetworkDriveAddDesc)
        : add_error;
    if (!add_error.empty()) spec.icon = ui::FormDialogIcon::Warning;
    spec.width_dip = 520;
    spec.form_height_dip = editing ? 190 : 150;
    spec.buttons = {{l10n::Get(I::Save), ui::FormDialogButtonKind::Primary}, {l10n::Get(I::Cancel)}};
    spec.default_button = 0;
    spec.cancel_button = 1;

    extensions::UiTree tree;
    tree.root.id = "network_drive_form";
    tree.root.gap = 10;

    extensions::UiNode address;
    address.id = "unc";
    address.type = extensions::UiNodeType::TextInput;
    address.state = "unc";
    address.text = Utf8(l10n::Get(I::SettingsNetworkDriveAddress));
    // All three kinds are accepted; the placeholder shows the common one.
    address.placeholder = Utf8(L"\\\\server\\share");
    address.helper = Utf8(l10n::Get(I::SettingsNetworkDriveAddressHint));
    address.validation = extensions::UiValidation{true, 3, 512,
        Utf8(l10n::Get(I::SettingsNetworkDriveAddressInvalid))};
    tree.root.children.push_back(std::move(address));

    extensions::UiNode user;
    user.id = "user";
    user.type = extensions::UiNodeType::TextInput;
    user.state = "user";
    user.text = Utf8(l10n::Get(I::SettingsNetworkDriveUser));
    user.placeholder = Utf8(l10n::Get(I::SettingsNetworkDriveSystemUser));
    tree.root.children.push_back(std::move(user));

    extensions::UiNode password;
    password.id = "password";
    password.type = extensions::UiNodeType::TextInput;
    password.state = "password";
    password.input_kind = "password";
    password.text = Utf8(l10n::Get(I::SettingsNetworkDrivePassword));
    password.placeholder = Utf8(l10n::Get(has_password ? I::SettingsNetworkDrivePasswordSaved
                                                       : I::SettingsNetworkDrivePasswordPrompt));
    tree.root.children.push_back(std::move(password));

    if (editing) {
        extensions::UiNode auto_row;
        auto_row.id = "auto";
        auto_row.type = extensions::UiNodeType::Checkbox;
        auto_row.state = "auto";
        auto_row.text = Utf8(l10n::Get(I::SettingsNetworkDriveAutoConnect));
        tree.root.children.push_back(std::move(auto_row));
    }

    tree.state = {{"unc", Utf8(draft.address)},
                  {"user", Utf8(draft.user)},
                  {"password", Utf8(keep_password)},
                  {"auto", draft.auto_connect ? "true" : "false"}};
    spec.form = std::move(tree);

    spec.on_closed = [dialog, owner, identity, index, has_password, keep_password](
                         int button, std::vector<extensions::UiStateEntry> states) {
        if (button != 0 || !IsWindow(owner) || GetAppState(owner) != identity) return;
        AppState* live = GetAppState(owner);
        if (!live) return;
        app::NetworkDriveEntry entry;
        const auto existing = app::NetworkDriveStore::Instance().Entries();
        if (index != SIZE_MAX && index < existing.size()) entry = existing[index];
        std::wstring typed_password;
        for (const auto& state : states) {
            if (state.key == "unc") entry.address = json::Wide(state.value);
            else if (state.key == "user") entry.user = json::Wide(state.value);
            else if (state.key == "password") typed_password = json::Wide(state.value);
            else if (state.key == "auto") entry.auto_connect = state.value == "true";
        }
        if (entry.address.empty()) {
            // Nothing to save yet: reopen with the same text rather than closing
            // on a no-op the user cannot see.
            ShowDriveForm(*live, index, l10n::Get(I::SettingsNetworkDriveAddressInvalid),
                          entry, typed_password);
            return;
        }
        // Untouched password box: keep what is saved.
        const std::wstring password = typed_password.empty() && has_password
            ? app::NetworkDriveStore::Instance().PasswordFor(entry.address)
            : typed_password;
        if (!app::NetworkDriveStore::Instance().Upsert(index, entry, password)) {
            // Not a share path, or the list is full.
            ShowDriveForm(*live, index,
                          l10n::Get(index == SIZE_MAX ? I::SettingsNetworkDriveAddressInvalid
                                                      : I::SettingsNetworkDriveFull),
                          entry, typed_password);
            return;
        }
        app::StartNetworkDriveConnect(owner);  // sign it in now; the row then says how it went
        live->notification_toast.Show(owner, l10n::Get(I::SettingsNetworkDrives), entry.address, false);
        InvalidateRect(owner, nullptr, FALSE);
    };
    if (dialog->Show(owner, std::move(spec), s.darkMode, s.accentColor)) return true;
    dialog->Destroy();
    return false;
}
}  // namespace

void ShowNetworkDriveEditor(AppState& s, size_t index) { ShowDriveForm(s, index); }
}  // namespace pulse
