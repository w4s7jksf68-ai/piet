// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// Implementation of piet::Shell. This is the ONLY translation unit in the
// project allowed to #include the vendored webview.h — see shell.h's header
// comment for why.
#include "piet/shell.h"

#include <cstdio>
#include <cstdlib>
#include <map>
#include <sstream>
#include <stdexcept>
#include <utility>

#include "bridge_internal.h"

// WEBVIEW_HEADER is intentionally NOT defined: this .cpp is the single
// implementation unit, so we want the vendored header's inline definitions
// compiled here (header-only mode). See vendor/webview/webview.h's own
// WEBVIEW_HEADER guard (~line 189) — leaving it undefined means the .cpp
// portion of the file (the browser_engine/webview classes) is compiled in,
// not just declarations.
#include "vendor/webview/webview.h"

#ifdef _WIN32
// IDI_PIET — generated into the build tree from resources/windows/resource.h
// by the packaging layer's RC step (piet/native/CMakeLists.txt's WIN32 branch
// puts that directory on the include path).
#include "resource.h"
#endif

namespace piet {

struct Shell::Impl {
  webview::webview view;
  std::map<std::string, RouteHandler> routes;
  std::map<std::string, AsyncRouteHandler> asyncRoutes;
  // Quit with unsaved work (requestQuit): true from asking the page until it
  // answers; quitSerial tells a stale timeout from the current one.
  bool quitWaiting = false;
  unsigned quitSerial = 0;
#ifdef __APPLE__
  id target = nullptr;  // the menu items' and the window's Objective-C target
#endif

  explicit Impl(bool debug) : view(debug, nullptr) {}
};

namespace {

// Minimal ad-hoc JSON string escaper for building small JS snippets (window
// title, event payload wrapping). We do NOT hand-roll JSON *parsing*
// anywhere in shell.cpp — route handlers own their own JSON via nlohmann/json
// (vendor/nlohmann/json.hpp) in bridge.cpp/main.cpp. This is purely for
// embedding a C++ string as a JS string literal safely.
std::string jsStringLiteral(const std::string& s) {
  std::string out;
  out.reserve(s.size() + 2);
  out.push_back('"');
  for (char c : s) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      default: out.push_back(c);
    }
  }
  out.push_back('"');
  return out;
}

#ifdef __APPLE__
// WS-N2 (2026-07-08): WKWebView installs no application menu bar on its own,
// so macOS never wires up the standard Cmd+C/V/X/A/Z text-editing shortcuts
// — those key equivalents are dispatched by NSApplication walking the menu
// bar for a matching item, not by the responder chain alone. Without an Edit
// menu exposing the stock selectors (cut:/copy:/paste:/selectAll:/undo:/
// redo:), Cmd+V is a silent no-op in every text input in the packaged .app
// (do-editor textarea, command input) even though nothing on the JS side
// blocks paste — this was verified separately; the fix is purely native-side.
//
// Builds the menu bar: the App menu (About, Settings, Quit — macOS shows the
// process name as its title whatever the item's own title), the menus the page
// describes (Shell::setMenuBar), and an Edit menu that starts with the six
// standard items, each targeting nil (first responder) with the exact stock
// AppKit selectors so whatever text control has focus handles them normally.
// The page's items and the App menu's About/Settings target the PietShellTarget
// object (shellTargetClass below), which runs `window.pietRunAction(name)` in
// the page; Quit and the window's close button go through Shell::requestQuit.
// Uses the same raw objc_msgSend idiom as the rest of the vendored webview.h
// WEBVIEW_COCOA backend (see webview::detail::objc::msg_send and the
// _cls/_sel/_str literal operators above it in vendor/webview/webview.h)
// instead of Objective-C syntax, so this stays plain C++ compiled-as-
// objective-c++ with no new language surface beyond what the vendored header
// already requires.
//
// Key-equivalent modifier flags (NSEvent.h's NSEventModifierFlagCommand/
// Shift/Option bit positions), declared by hand rather than pulling in a
// framework header, matching how webview.h's own WEBVIEW_COCOA section
// declares just the AppKit enum values it needs without ever #including
// <AppKit/AppKit.h>. addItemWithTitle:action:keyEquivalent: defaults new items
// to Command-only; setKeyEquivalentModifierMask: replaces the mask, not merges.
constexpr NSUInteger kCommandMask = 1 << 20;
constexpr NSUInteger kShiftMask = 1 << 17;
constexpr NSUInteger kOptionMask = 1 << 19;

id nsString(const std::string& s) {
  using namespace webview::detail;
  return objc::msg_send<id>("NSString"_cls, "stringWithUTF8String:"_sel, s.c_str());
}

Shell* shellOf(id target) { return (Shell*)objc_getAssociatedObject(target, "pietShell"); }

// The Objective-C class of Impl::target, created at runtime (the
// objc_allocateClassPair idiom webview.h uses for its delegates):
// pietRunAction: (a page menu item — its representedObject is the action
// name), pietQuit: (Quit) and windowShouldClose: (the window's close button;
// the window closes only when the page agrees, through requestQuit).
Class shellTargetClass() {
  using namespace webview::detail;
  static Class cls = nullptr;
  if (cls) return cls;
  cls = objc_allocateClassPair((Class) "NSObject"_cls, "PietShellTarget", 0);
  class_addMethod(cls, "pietRunAction:"_sel, (IMP)(+[](id self, SEL, id item) {
                    Shell* shell = shellOf(self);
                    id name = objc::msg_send<id>(item, "representedObject"_sel);
                    auto cname = name ? objc::msg_send<const char*>(name, "UTF8String"_sel) : nullptr;
                    if (shell && cname) {
                      shell->evalJs("window.pietRunAction && window.pietRunAction(" +
                                    jsStringLiteral(cname) + ")");
                    }
                  }),
                  "v@:@");
  class_addMethod(cls, "pietQuit:"_sel, (IMP)(+[](id self, SEL, id) {
                    if (Shell* shell = shellOf(self)) shell->requestQuit();
                  }),
                  "v@:@");
  class_addMethod(cls, "windowShouldClose:"_sel, (IMP)(+[](id self, SEL, id) -> BOOL {
                    if (Shell* shell = shellOf(self)) shell->requestQuit();
                    return NO;
                  }),
                  "c@:@");
  objc_registerClassPair(cls);
  return cls;
}

id addMenuItem(id menu, const std::string& title, SEL action, const std::string& key,
               NSUInteger mask, id target, const char* actionName) {
  using namespace webview::detail;
  id item = objc::msg_send<id>(menu, "addItemWithTitle:action:keyEquivalent:"_sel,
                               nsString(title), action, nsString(key));
  if (!key.empty()) objc::msg_send<void>(item, "setKeyEquivalentModifierMask:"_sel, mask);
  if (target) objc::msg_send<void>(item, "setTarget:"_sel, target);
  if (actionName) {
    objc::msg_send<void>(item, "setRepresentedObject:"_sel, nsString(actionName));
  }
  return item;
}

id addSubmenu(id menubar, const std::string& title) {
  using namespace webview::detail;
  id top = objc::msg_send<id>(objc::msg_send<id>("NSMenuItem"_cls, "alloc"_sel), "init"_sel);
  objc::msg_send<void>(menubar, "addItem:"_sel, top);
  id menu = objc::msg_send<id>(objc::msg_send<id>("NSMenu"_cls, "alloc"_sel),
                               "initWithTitle:"_sel, nsString(title));
  objc::msg_send<void>(top, "setSubmenu:"_sel, menu);
  return menu;
}

void addSeparator(id menu) {
  using namespace webview::detail;
  objc::msg_send<void>(menu, "addItem:"_sel,
                       objc::msg_send<id>("NSMenuItem"_cls, "separatorItem"_sel));
}

// Must first run before Shell::run() calls the underlying webview::run()
// (which blocks pumping NSApp's run loop) — see the call site below; the
// `app.menu` route runs it again with the page's menus.
void installMainMenu(id target, const std::vector<Shell::Menu>& pageMenus) {
  using namespace webview::detail;  // brings in objc::msg_send + _cls/_sel/_str

  id menubar = objc::msg_send<id>(objc::msg_send<id>("NSMenu"_cls, "alloc"_sel), "init"_sel);

  id appMenu = addSubmenu(menubar, "PIET");
  addMenuItem(appMenu, "About PIET", "pietRunAction:"_sel, "", 0, target, "about");
  addSeparator(appMenu);
  addMenuItem(appMenu, "Settings\xE2\x80\xA6", "pietRunAction:"_sel, ",", kCommandMask, target,
              "settings");
  addSeparator(appMenu);
  addMenuItem(appMenu, "Quit PIET", "pietQuit:"_sel, "q", kCommandMask, target, nullptr);

  // Edit sits second, as in every Cocoa app, when the page has no Edit menu.
  std::vector<Shell::Menu> menus = pageMenus;
  bool hasEdit = false;
  for (const auto& m : menus) hasEdit = hasEdit || m.title == "Edit";
  if (!hasEdit) menus.insert(menus.begin() + (menus.empty() ? 0 : 1), Shell::Menu{"Edit", {}});

  id app = objc::msg_send<id>("NSApplication"_cls, "sharedApplication"_sel);
  for (const auto& m : menus) {
    id menu = addSubmenu(menubar, m.title);
    if (m.title == "Edit") {
      // Undo, Redo, separator, Cut, Copy, Paste, Select All — the standard
      // six (seven with the separator) every Cocoa app ships.
      addMenuItem(menu, "Undo", "undo:"_sel, "z", kCommandMask, nullptr, nullptr);
      addMenuItem(menu, "Redo", "redo:"_sel, "z", kCommandMask | kShiftMask, nullptr, nullptr);
      addSeparator(menu);
      addMenuItem(menu, "Cut", "cut:"_sel, "x", kCommandMask, nullptr, nullptr);
      addMenuItem(menu, "Copy", "copy:"_sel, "c", kCommandMask, nullptr, nullptr);
      addMenuItem(menu, "Paste", "paste:"_sel, "v", kCommandMask, nullptr, nullptr);
      addMenuItem(menu, "Select All", "selectAll:"_sel, "a", kCommandMask, nullptr, nullptr);
      if (!m.items.empty()) addSeparator(menu);
    }
    for (const auto& it : m.items) {
      if (it.separator) {
        addSeparator(menu);
        continue;
      }
      NSUInteger mask = kCommandMask | (it.shift ? kShiftMask : 0) | (it.alt ? kOptionMask : 0);
      addMenuItem(menu, it.label, "pietRunAction:"_sel, it.key, mask, target, it.action.c_str());
    }
    if (m.title == "Help") objc::msg_send<void>(app, "setHelpMenu:"_sel, menu);
  }

  objc::msg_send<void>(app, "setMainMenu:"_sel, menubar);
}

// S6 (OVERHEAD-ZERO campaign) — drag-and-drop file open. Two known traps,
// both handled here + in app.js's dragover/drop listeners (see app.js):
//
//   1. WKWebView will navigate away. If nothing preventDefault()s the DOM
//      `dragover`/`drop` events, WebKit's own default action for a dropped
//      file is to navigate the whole window to it. That fix is JS-side
//      (app.js) — this override does NOT replace WKWebView's own drag
//      handling, it chains to it (see below), so the DOM events still
//      reach the page for app.js to preventDefault().
//   2. The webview cannot see real paths. Even with the DOM `drop` event
//      firing normally, the File/DataTransfer JS receives is a sandboxed,
//      opaque reference — WKWebView never exposes a real filesystem path to
//      page script. The ONLY place the real path exists is the AppKit drag
//      pasteboard, one level below WebKit's own event synthesis — native
//      code only.
//
// Fix: add performDragOperation: to the SAME runtime-created WKWebView
// subclass ("PietFirstMouseWKWebView") the acceptsFirstMouse: patch above
// already installs (first_mouse_webview_class(), webview.h) —
// class_addMethod works on an already-registered class from any
// translation unit, so this needs no change to the vendored header. The
// override reads the real path off the drag pasteboard and pushes it to JS
// over the EXISTING pietEvents channel (Shell::postEvent — the same push
// mechanism run-progress ticks and request_dialog already use), tagged
// {"kind":"file_dropped"} so app.js's initPietEventsBridge() can route it
// into onOpenFile(path) — the SAME knownPath leg the Recent-files reopen
// already uses, i.e. the SAME /api/open -> handlers::runUse() path the
// `use` command itself runs. It then chains to WKWebView's OWN original
// implementation (captured via class_getMethodImplementation BEFORE this
// method existed on the subclass, so it's genuinely the superclass's
// behavior, not a recursive call into this same override) so nothing else
// about drag-and-drop changes.
void installFileDropHandler(Shell* shell, void* nsWindowPtr) {
  using namespace webview::detail;  // objc::msg_send + _cls/_sel/_str

  id nsWindow = (id)nsWindowPtr;
  if (!nsWindow) return;
  id webviewId = objc::msg_send<id>(nsWindow, "contentView"_sel);
  if (!webviewId) return;

  // Stash `shell` on the actual webview instance so the (captureless, C-
  // function-pointer) IMP below can reach Shell::postEvent() — same
  // objc_setAssociatedObject idiom webview.h's own
  // create_script_message_handler() uses to reach its owning
  // cocoa_wkwebview_engine*.
  objc_setAssociatedObject(webviewId, "pietFileDropShell", (id)shell,
                           OBJC_ASSOCIATION_ASSIGN);

  Class cls = object_getClass(webviewId);
  class_addMethod(
      cls, "performDragOperation:"_sel,
      (IMP)(+[](id self, SEL cmd, id sender) -> BOOL {
        id pasteboard = objc::msg_send<id>(sender, "draggingPasteboard"_sel);
        id urlClasses =
            objc::msg_send<id>("NSArray"_cls, "arrayWithObject:"_sel, "NSURL"_cls);
        id urls = objc::msg_send<id>(pasteboard, "readObjectsForClasses:options:"_sel,
                                     urlClasses, (id)nullptr);
        id url = objc::msg_send<id>(urls, "firstObject"_sel);
        // isFileURL guards against a non-file drag (e.g. a dragged hyperlink)
        // landing here with a garbage "path" (NSURL.path on a web URL is
        // just its URL path component, not a filesystem path).
        BOOL isFile = url && objc::msg_send<BOOL>(url, "isFileURL"_sel);
        id nsPath = isFile ? objc::msg_send<id>(url, "path"_sel) : nullptr;
        auto cpath =
            nsPath ? objc::msg_send<const char*>(nsPath, "UTF8String"_sel) : nullptr;
        if (cpath) {
          auto* pietShell = (Shell*)objc_getAssociatedObject(self, "pietFileDropShell");
          if (pietShell) {
            // Shared with the Windows producer (bridge_internal.cpp) so both
            // platforms emit the exact same ordered Boundary-B shape and path
            // escaping. shell.cpp still stays nlohmann-free — the serializer
            // is declared in bridge_internal.h and defined next to the other
            // shim sources.
            pietShell->postEvent(piet::internal::fileDroppedEventJson(cpath));
          }
        }
        auto orig = (BOOL(*)(id, SEL, id))class_getMethodImplementation(
            (Class) "WKWebView"_cls, "performDragOperation:"_sel);
        return orig ? orig(self, cmd, sender) : YES;
      }),
      "c@:@");
}
#endif  // __APPLE__

}  // namespace

Shell::Shell(bool debug) : impl_(new Impl(debug)) {
#ifdef __linux__
  // The frontend is loaded from the packaged file:// tree. WebKitGTK otherwise
  // refuses its ES-module imports as cross-origin local-file requests.
  GtkWidget* webview = gtk_bin_get_child(GTK_BIN(impl_->view.window()));
  WebKitSettings* settings = webkit_web_view_get_settings(WEBKIT_WEB_VIEW(webview));
  webkit_settings_set_allow_file_access_from_file_urls(settings, TRUE);
#endif
#ifdef _WIN32
  // The PE resource supplies Explorer/shortcut branding; set the already-
  // created top-level WebView2 HWND as well so the same icon appears in the
  // title bar, Alt-Tab switcher, and taskbar.
  // window() is null when the WebView2 runtime is missing (the engine's
  // constructor bails early). The installer normally provides the runtime, but
  // the portable zip cannot, and carrying on from here crashes with no message.
  HWND hwnd = static_cast<HWND>(impl_->view.window());
  if (!hwnd) {
    MessageBoxW(nullptr,
                L"PIET needs the Microsoft Edge WebView2 Runtime, and it could not be "
                L"started on this PC.\n\nInstall the Evergreen runtime from "
                L"https://developer.microsoft.com/microsoft-edge/webview2/ and open PIET "
                L"again.",
                L"PIET", MB_OK | MB_ICONERROR);
    ExitProcess(1);
  }
  HINSTANCE module = GetModuleHandleW(nullptr);
  // NOT named `small`/`large`: <rpcndr.h> (reached via objbase.h) #defines
  // `small` to `char`, which would silently mangle a variable of that name.
  HICON iconBig = static_cast<HICON>(
      LoadImageW(module, MAKEINTRESOURCEW(IDI_PIET), IMAGE_ICON,
                 GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_SHARED));
  HICON iconSmall = static_cast<HICON>(
      LoadImageW(module, MAKEINTRESOURCEW(IDI_PIET), IMAGE_ICON,
                 GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED));
  if (iconBig) SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(iconBig));
  if (iconSmall) SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(iconSmall));
#endif
}

Shell::~Shell() { delete impl_; }

void Shell::setTitle(const std::string& title) { impl_->view.set_title(title); }

void Shell::setSize(int width, int height, bool resizable) {
  // WEBVIEW_HINT_NONE = 0 (fixed-but-user-resizable per platform default),
  // WEBVIEW_HINT_FIXED = 3 disables resizing entirely.
  impl_->view.set_size(width, height, resizable ? WEBVIEW_HINT_NONE : WEBVIEW_HINT_FIXED);
}

void Shell::navigate(const std::string& url) { impl_->view.navigate(url); }

void Shell::setVirtualHostMapping(const std::string& host, const std::string& folder) {
#ifdef _WIN32
  // WEBVIEW_EDGE backend only — see the WP-W4 patch in vendor/webview/webview.h.
  // WS-N2 (2026-07-08): a failed mapping means the packaged frontend has no
  // folder to serve over https://<host>/ — main.cpp's navigateFrontend()
  // would then navigate a URL that resolves to nothing (the first Windows
  // canary's silent dead app: ERR_NAME_NOT_RESOLVED with no diagnostic).
  // set_virtual_host_mapping() now returns false and has already printed
  // which step failed (see its patch comment in webview.h); fail loud and
  // immediately here instead of limping into a blank/DNS-error window.
  if (!impl_->view.set_virtual_host_mapping(host, folder)) {
    std::fprintf(stderr,
                 "FATAL: failed to map virtual host '%s' to folder '%s' "
                 "(see the webview: diagnostic above for which step failed) "
                 "- the packaged frontend cannot be served; refusing to "
                 "start with a dead window.\n",
                 host.c_str(), folder.c_str());
    std::exit(1);
  }
#else
  // macOS/Linux load the frontend over file:// directly (navigateFrontend in
  // main.cpp); no host mapping. Referenced only inside main.cpp's _WIN32
  // branch, so this body never runs off-Windows — kept as a no-op so the
  // Shell interface stays platform-uniform.
  (void)host;
  (void)folder;
#endif
}

void Shell::initJs(const std::string& js) { impl_->view.init(js); }

#ifdef __linux__
namespace {

void addGtkFileFilter(GtkFileChooser* chooser, const std::string& extensions) {
  if (extensions.empty()) return;
  GtkFileFilter* filter = gtk_file_filter_new();
  gtk_file_filter_set_name(filter, extensions.c_str());
  std::istringstream parts(extensions);
  std::string ext;
  while (std::getline(parts, ext, ',')) {
    if (!ext.empty()) gtk_file_filter_add_pattern(filter, ("*." + ext).c_str());
  }
  gtk_file_chooser_add_filter(chooser, filter);
  GtkFileFilter* all = gtk_file_filter_new();
  gtk_file_filter_set_name(all, "All files");
  gtk_file_filter_add_pattern(all, "*");
  gtk_file_chooser_add_filter(chooser, all);
}

std::string runGtkFileDialog(GtkWidget* dialog) {
  std::string path;
  if (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT) {
    char* filename = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dialog));
    if (filename) {
      path = filename;
      g_free(filename);
    }
  }
  gtk_widget_destroy(dialog);
  return path;
}

}  // namespace
#endif

std::string Shell::openFileDialog(const std::string& exts) {
#if defined(__APPLE__) || defined(_WIN32)
  return impl_->view.show_open_dialog(exts);
#elif defined(__linux__)
  GtkWidget* dialog = gtk_file_chooser_dialog_new(
      "Open file", GTK_WINDOW(impl_->view.window()), GTK_FILE_CHOOSER_ACTION_OPEN,
      "_Cancel", GTK_RESPONSE_CANCEL, "_Open", GTK_RESPONSE_ACCEPT, nullptr);
  gtk_file_chooser_set_local_only(GTK_FILE_CHOOSER(dialog), TRUE);
  addGtkFileFilter(GTK_FILE_CHOOSER(dialog), exts);
  return runGtkFileDialog(dialog);
#else
  (void)exts;
  return std::string();
#endif
}

// N1 (P8.1-W2): thin forwarder to the vendored backend's native save panel,
// beside openFileDialog and with the same UI-thread contract (see shell.h).
std::string Shell::saveFileDialog(const std::string& suggestedName, const std::string& ext) {
#if defined(__APPLE__) || defined(_WIN32)
  return impl_->view.show_save_dialog(suggestedName, ext);
#elif defined(__linux__)
  GtkWidget* dialog = gtk_file_chooser_dialog_new(
      "Save file", GTK_WINDOW(impl_->view.window()), GTK_FILE_CHOOSER_ACTION_SAVE,
      "_Cancel", GTK_RESPONSE_CANCEL, "_Save", GTK_RESPONSE_ACCEPT, nullptr);
  GtkFileChooser* chooser = GTK_FILE_CHOOSER(dialog);
  gtk_file_chooser_set_local_only(chooser, TRUE);
  gtk_file_chooser_set_do_overwrite_confirmation(chooser, TRUE);
  if (!suggestedName.empty()) gtk_file_chooser_set_current_name(chooser, suggestedName.c_str());
  addGtkFileFilter(chooser, ext);
  return runGtkFileDialog(dialog);
#else
  (void)suggestedName;
  (void)ext;
  return std::string();
#endif
}

std::string Shell::openFolderDialog() {
#if defined(__APPLE__)
  using namespace webview::detail;
  objc::autoreleasepool pool;
  id panel = objc::msg_send<id>("NSOpenPanel"_cls, "openPanel"_sel);
  objc::msg_send<void>(panel, "setCanChooseFiles:"_sel, NO);
  objc::msg_send<void>(panel, "setCanChooseDirectories:"_sel, YES);
  objc::msg_send<void>(panel, "setCanCreateDirectories:"_sel, YES);
  objc::msg_send<void>(panel, "setAllowsMultipleSelection:"_sel, NO);
  if (objc::msg_send<NSModalResponse>(panel, "runModal"_sel) != NSModalResponseOK) return "";
  id url = objc::msg_send<id>(objc::msg_send<id>(panel, "URLs"_sel), "firstObject"_sel);
  id path = url ? objc::msg_send<id>(url, "path"_sel) : nullptr;
  auto cpath = path ? objc::msg_send<const char*>(path, "UTF8String"_sel) : nullptr;
  return cpath ? std::string(cpath) : std::string();
#elif defined(_WIN32)
  // The Common Item Dialog in folder mode, on the UI thread's STA (the same
  // context webview.h's show_open_dialog relies on).
  std::string result;
  IFileOpenDialog* dialog = nullptr;
  if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                              IID_IFileOpenDialog, reinterpret_cast<void**>(&dialog))) ||
      !dialog) {
    return result;
  }
  dialog->SetOptions(static_cast<FILEOPENDIALOGOPTIONS>(FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM));
  if (SUCCEEDED(dialog->Show(static_cast<HWND>(impl_->view.window())))) {
    IShellItem* item = nullptr;
    if (SUCCEEDED(dialog->GetResult(&item)) && item) {
      PWSTR path = nullptr;
      if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
        result = webview::detail::narrow_string(path);
        CoTaskMemFree(path);
      }
      item->Release();
    }
  }
  dialog->Release();
  return result;
#elif defined(__linux__)
  GtkWidget* dialog = gtk_file_chooser_dialog_new(
      "Choose folder", GTK_WINDOW(impl_->view.window()), GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER,
      "_Cancel", GTK_RESPONSE_CANCEL, "_Choose", GTK_RESPONSE_ACCEPT, nullptr);
  gtk_file_chooser_set_local_only(GTK_FILE_CHOOSER(dialog), TRUE);
  return runGtkFileDialog(dialog);
#else
  return std::string();
#endif
}

bool Shell::setMenuBar(const std::vector<Menu>& menus) {
#ifdef __APPLE__
  installMainMenu(impl_->target, menus);
  return true;
#else
  (void)menus;
  return false;
#endif
}

void Shell::requestQuit() {
#ifdef __APPLE__
  if (impl_->quitWaiting) return;  // already asked; the page answers once
  impl_->quitWaiting = true;
  // A page still booting has no pietQuitRequested and nothing to lose yet.
  evalJs(
      "window.pietQuitRequested ? window.pietQuitRequested()"
      " : window.pietNative.request('app.quit', {quit: true})");
  // A page that never answers (hung, blank) must not keep the app open.
  struct Timeout {
    Shell* shell;
    unsigned serial;
  };
  constexpr int64_t kQuitTimeoutNs = 3LL * 1000 * 1000 * 1000;
  dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, kQuitTimeoutNs), dispatch_get_main_queue(),
                   new Timeout{this, ++impl_->quitSerial}, [](void* p) {
                     auto* t = static_cast<Timeout*>(p);
                     if (t->shell->impl_->quitWaiting && t->shell->impl_->quitSerial == t->serial) {
                       t->shell->terminate();
                     }
                     delete t;
                   });
#else
  // No menu bar and no close hook call this off macOS.
  terminate();
#endif
}

void Shell::answerQuit(bool quit) {
  impl_->quitWaiting = false;
  if (quit) terminate();
}

void Shell::sendCommandKeyForTest(const std::string& key, bool shift) {
#ifdef __APPLE__
  // Activation is asynchronous: wait (up to 2 s, in 100 ms steps) for the
  // window to become key, so the event takes the path a typed chord takes —
  // with no key window AppKit hands a ⌘-key straight to the menu bar.
  struct Press {
    Shell* shell;
    std::string key;
    bool shift;
    int triesLeft;
    static void step(void* p) {
      using namespace webview::detail;
      auto* press = static_cast<Press*>(p);
      id app = objc::msg_send<id>("NSApplication"_cls, "sharedApplication"_sel);
      id window = (id)press->shell->impl_->view.window();
      const bool isKey = objc::msg_send<BOOL>(window, "isKeyWindow"_sel);
      if (!isKey && press->triesLeft-- > 0) {
        dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, 100LL * 1000 * 1000),
                         dispatch_get_main_queue(), press, &Press::step);
        return;
      }
      // Virtual key codes (Carbon's kVK_ANSI_*) for the keys the smoke journey
      // presses; WebKit derives the DOM `code` from them.
      static const std::map<std::string, unsigned short> kKeyCodes = {
          {"=", 0x18}, {"-", 0x1B}, {"0", 0x1D}, {"q", 0x0C}};
      auto code = kKeyCodes.find(press->key);
      std::printf("[ui-smoke] native key: Cmd%s+%s (window is key: %s)\n",
                  press->shift ? "+Shift" : "", press->key.c_str(), isKey ? "yes" : "no");
      std::fflush(stdout);
      NSUInteger flags = kCommandMask | (press->shift ? kShiftMask : 0);
      long windowNumber = objc::msg_send<long>(window, "windowNumber"_sel);
      double now = objc::msg_send<double>(
          objc::msg_send<id>("NSProcessInfo"_cls, "processInfo"_sel), "systemUptime"_sel);
      for (NSUInteger type : {NSUInteger(10), NSUInteger(11)}) {  // NSEventTypeKeyDown, KeyUp
        id event = objc::msg_send<id>(
            "NSEvent"_cls,
            "keyEventWithType:location:modifierFlags:timestamp:windowNumber:context:characters:"
            "charactersIgnoringModifiers:isARepeat:keyCode:"_sel,
            type, CGPointMake(0, 0), flags, now, windowNumber, (id) nullptr,
            nsString(press->key), nsString(press->key), NO,
            code == kKeyCodes.end() ? (unsigned short)0 : code->second);
        objc::msg_send<void>(app, "sendEvent:"_sel, event);
      }
      delete press;
    }
  };
  impl_->view.dispatch([this, key, shift] {
    using namespace webview::detail;
    id app = objc::msg_send<id>("NSApplication"_cls, "sharedApplication"_sel);
    id window = (id)impl_->view.window();
    objc::msg_send<void>(app, "activateIgnoringOtherApps:"_sel, YES);
    objc::msg_send<void>(window, "makeKeyAndOrderFront:"_sel, nullptr);
    Press::step(new Press{this, key, shift, 20});
  });
#else
  (void)key;
  (void)shift;
#endif
}

void Shell::sendTerminateForTest() {
#ifdef __APPLE__
  impl_->view.dispatch([] {
    using namespace webview::detail;
    std::printf("[ui-smoke] native: [NSApp terminate:] (a system quit)\n");
    std::fflush(stdout);
    id app = objc::msg_send<id>("NSApplication"_cls, "sharedApplication"_sel);
    objc::msg_send<void>(app, "terminate:"_sel, nullptr);
  });
#endif
}

// A6-01 (stabilization W3): shell.h documents evalJs/postEvent as "safe from
// any thread, marshalled onto the UI thread" — but this body used to call
// view.eval() directly, so the do-run worker thread's ~100ms RunProgress
// postEvent()s drove WKWebView/WebView2 JS evaluation off the UI thread.
// dispatch() queues the closure onto the webview's own main loop, making the
// implementation match the documented contract. (webview::dispatch is safe
// both before run() — queued until the loop starts — and from the UI thread
// itself.)
void Shell::evalJs(const std::string& js) {
  impl_->view.dispatch([impl = impl_, js] { impl->view.eval(js); });
}

void Shell::postEvent(const std::string& jsonPayload) {
  // Dispatch a CustomEvent carrying the (already-serialized) JSON payload as
  // `detail`. We parse-then-rewrap in JS (JSON.parse) rather than trying to
  // splice raw JSON into the JS source, so the payload's own quoting/escaping
  // is handled by the JS engine's own JSON parser instead of our C++ escaper.
  std::string js = "window.__pietDispatchEvent(" + jsStringLiteral(jsonPayload) + ")";
  evalJs(js);
}

void Shell::installBridge() {
  // 1) Install the pietEvents push-channel shim ahead of any page load. This
  //    defines a tiny EventTarget-backed object at window.pietEvents with a
  //    single method JS code uses to subscribe: pietEvents.addEventListener
  //    ("piet-event", handler). window.__pietDispatchEvent is the internal
  //    entry point postEvent() calls via eval(). Source text lives in
  //    bridge_internal.cpp so selftest.cpp can run the SAME string through a
  //    real (headless, Node) JS engine rather than a paraphrased copy.
  initJs(piet::internal::pietEventsShimJs());

#ifdef _WIN32
  // WebView2 exposes a dropped DOM File's real path only through
  // postMessageWithAdditionalObjects -> ICoreWebView2File. Keep that
  // platform transport behind Shell and convert it immediately into the
  // same file_dropped pietEvents payload macOS emits above.
  impl_->view.set_file_message_handler(
      [this](const std::string& tag, const std::string& path) -> bool {
        if (tag != piet::internal::kPietFileDropMessageTag || path.empty()) {
          return false;
        }
        postEvent(piet::internal::fileDroppedEventJson(path));
        return true;
      });
  initJs(piet::internal::pietWindowsFileDropShimJs());
#endif

  // 2) Install window.pietNative.request(path, body) as a thin wrapper over
  //    ONE underlying webview bind(), `pietNativeInvoke(path, bodyJson)` ->
  //    Promise<string>. Fan-out to per-path handlers happens on the C++ side
  //    in the bind callback below, so JS always sees a single stable entry
  //    point regardless of how many routes M1+ registers.
  initJs(piet::internal::pietNativeRequestShimJs());

  impl_->view.bind("pietNativeInvoke",
                    [this](const std::string& seq, const std::string& req, void*) {
                      // req is a JSON array-of-strings: ["path", "bodyJson"]
                      // (webview's bind() protocol packs JS call arguments as
                      // a JSON array string). We do a tiny hand-rolled split
                      // here rather than pulling nlohmann/json into shell.cpp
                      // (kept dependency-free per the header comment); the
                      // route handlers themselves use nlohmann/json for the
                      // real payload.
                      // req looks like: ["echo","{\"msg\":\"hi\"}"] (webview's
                      // bind() protocol packs JS call arguments as a JSON
                      // array string). Parsing lives in bridge.cpp (uses
                      // nlohmann/json) to keep shell.cpp's only vendored
                      // dependency the webview header itself.
                      std::string path, bodyJson;
                      std::tie(path, bodyJson) = piet::internal::parseInvokeArgs(req);

                      // M4b: async routes (do/do_string) — the handler owns
                      // resolving this seq itself, from whatever worker
                      // thread it spawns; we do NOT call resolve() here (that
                      // would race the async handler's own eventual resolve
                      // call, and webview only expects resolve() ONCE per
                      // seq).
                      auto asyncIt = impl_->asyncRoutes.find(path);
                      if (asyncIt != impl_->asyncRoutes.end()) {
                        try {
                          asyncIt->second(this, seq, bodyJson);
                        } catch (const std::exception& e) {
                          std::string msg = e.what();
                          impl_->view.resolve(seq, 1,
                                               "{\"code\":\"handler_exception\",\"message\":" +
                                                   jsStringLiteral(msg) + "}");
                        }
                        return;
                      }

                      auto it = impl_->routes.find(path);
                      BridgeResult result;
                      if (it == impl_->routes.end()) {
                        result = BridgeResult::failure(
                            R"({"code":"unknown_route","message":"no handler for path"})");
                      } else {
                        try {
                          result = it->second(bodyJson);
                        } catch (const std::exception& e) {
                          std::string msg = e.what();
                          result = BridgeResult::failure(
                              "{\"code\":\"handler_exception\",\"message\":" +
                              jsStringLiteral(msg) + "}");
                        }
                      }
                      impl_->view.resolve(seq, result.ok ? 0 : 1, result.json);
                    },
                    nullptr);
}

void Shell::bindRoute(const std::string& path, RouteHandler handler) {
  impl_->routes[path] = std::move(handler);
}

void Shell::bindAsyncRoute(const std::string& path, AsyncRouteHandler handler) {
  impl_->asyncRoutes[path] = std::move(handler);
}

void Shell::resolveInvoke(const std::string& seq, bool ok, const std::string& json) {
  // webview's resolve() is documented safe from any thread (dispatches onto
  // the UI thread's run loop internally — see shell.h's threading note);
  // this is the SAME call the synchronous bind() callback above uses, just
  // exposed for an async handler's worker thread to call once, later.
  impl_->view.resolve(seq, ok ? 0 : 1, json);
}

void Shell::run() {
#ifdef __APPLE__
  {
    using namespace webview::detail;
    impl_->target = objc::msg_send<id>((id)shellTargetClass(), "new"_sel);
    objc_setAssociatedObject(impl_->target, "pietShell", (id)this, OBJC_ASSOCIATION_ASSIGN);
    // The window has no delegate of its own (webview.h sets none), so its
    // close button can ask first (windowShouldClose: above).
    objc::msg_send<void>((id)impl_->view.window(), "setDelegate:"_sel, impl_->target);
    // The system's own quit (Dock > Quit, logging out, a script's `quit`)
    // asks the application delegate, whose applicationShouldTerminate:
    // (webview.h) stops the run loop without asking the page. Replace it on
    // that delegate's class: ask through requestQuit and cancel this
    // termination. The page's answer (or requestQuit's timeout) then ends the
    // app through terminate(), which stops the run loop directly and does not
    // come back here.
    id app = objc::msg_send<id>("NSApplication"_cls, "sharedApplication"_sel);
    id delegate = objc::msg_send<id>(app, "delegate"_sel);
    objc_setAssociatedObject(delegate, "pietShell", (id)this, OBJC_ASSOCIATION_ASSIGN);
    class_replaceMethod(object_getClass(delegate), "applicationShouldTerminate:"_sel,
                        (IMP)(+[](id self, SEL, id) -> int {
                          if (Shell* shell = shellOf(self)) shell->requestQuit();
                          return 0;  // NSTerminateCancel
                        }),
                        "i@:@");
  }
  // Must happen before the underlying webview::run() below starts pumping
  // NSApp's run loop — see installMainMenu()'s doc comment.
  installMainMenu(impl_->target, {});
  // S6 (OVERHEAD-ZERO, drag-and-drop file open): not "must" for the same
  // reason (a drop can't physically happen before the window is on screen)
  // but IS safe this early — impl_->view's NSWindow/WKWebView are already
  // fully constructed by the time Shell's own constructor returns
  // (cocoa_wkwebview_engine sets both up synchronously via a nested
  // run-loop trick — see on_application_did_finish_launching in
  // webview.h). See installFileDropHandler()'s doc comment above for the
  // full design.
  installFileDropHandler(this, impl_->view.window());
#endif
  impl_->view.run();
}

void Shell::terminate() { impl_->view.terminate(); }

void Shell::terminateFromAnyThread() {
  // dispatch() queues the closure onto the platform UI thread's run loop
  // (dispatch_async on the main GCD queue on macOS — see the vendored
  // webview.h cocoa_wkwebview_engine::dispatch), so the actual terminate()
  // executes on the UI thread regardless of the calling thread. `this` is
  // safe to capture: the Shell owner joins/awaits the calling thread before
  // destroying the Shell (see main.cpp runUiSmoke's terminator join).
  impl_->view.dispatch([this]() { impl_->view.terminate(); });
}

}  // namespace piet
