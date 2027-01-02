# NativeTabBar

[Japanese README](./README_jp.md)

NativeTabBar is a resident desktop application that integrates Windows Explorer (`explorer.exe`) with a custom tab bar so you can use it like a tabbed file manager.
Instead of hooking into or modifying Explorer itself, it places an independent tool window tightly above Explorer, providing stable behavior and high compatibility.

![NativeTabBar above the File Explorer tab, address bar, and toolbar with drive E selected](./screenshot.jpg)

## Download

[Download the latest release](https://github.com/keasj/NativeTabBar/releases/latest). Under **Assets**, choose the ZIP by its filename ending. Use x64 for most installations on 64-bit Windows.

| Build | English installer | Japanese installer |
| --- | --- | --- |
| x64 (64-bit) | `-x64-en.zip` | `-x64-ja.zip` |
| x86 (32-bit) | `-x86-en.zip` | `-x86-ja.zip` |

Extract the entire ZIP and run `setup.exe` alongside `Setup.msi`. Switching between x64 and x86 replaces the installed build, even at the same version.

## Features

- **Tabbed window integration**
  - Multiple Explorer windows are managed across the system and consolidated into a single tab bar window.
- **Drag and drop support**
  - Reorder tabs with left-button drag
  - Drag a tab out of the tab bar and drop it outside the Explorer window to move that tab into a new window and close the source tab
  - Move or copy files and folders onto tabs by dropping items from outside; Ctrl copies, Shift moves, and Ctrl+Shift creates a shortcut
  - A new Explorer opened from the desktop is absorbed after successful navigation; an existing matching tab is selected. Bringing an independent window to the foreground does not absorb it
  - When absorbed by dragging, Control Panel items such as Power Options are added as separate tabs even when an equivalent tab already exists
  - Right-drag files or folders onto a tab to open the destination folder’s Explorer drop menu. Hold Shift when dropping to open the NativeTabBar menu with copy, move, symbolic link, and shortcut commands
  - With Alt or Ctrl+Shift during a left drag, symbolic links and shortcuts are first created with standard-user privileges. Only permission failures are retried once in a dedicated worker after UAC approval; existing destinations are never overwritten. Cancelling UAC preserves completed items; any other failure in the batch is still reported. The tab bar remains at standard-user privileges.
- **Seamless tracking and UI integration**
  - Tracks Explorer position, size, and DPI scale changes in real time
  - Automatically follows the Windows dark/light mode setting
  - Matches the tab bar background and selected tab to Explorer when their colors are available. The selected tab has a gray outline in light mode and a blue outline in dark mode.
- **Stable resident behavior**
  - Stays in the system tray and manages resources appropriately in the background
  - Because the application is highly independent from Explorer itself, it is designed to be less affected by Windows updates and similar changes

## Requirements

- Windows 10 or Windows 11. The x64 build requires x64 application support. The x86 build was tested under WOW64 on 64-bit Windows. It has not been tested on 32-bit Windows.
- Both Release builds run without installing the Microsoft Visual C++ Redistributable.

## Selecting another tab while switching

When an existing tab is still opening, selecting another tab cancels the previous selection's wait and prioritizes the latest selection. This applies both while checking availability and after navigation has started. Results from the cancelled request do not update the selected tab, and cancellation does not show a warning.

This cancellation does not apply to adding or closing tabs, or absorbing another window. Loading already started inside Explorer is not guaranteed to stop immediately.

## Tab selection for desktop launches

Only when a folder, special item, or shortcut to one is opened from the desktop, select an existing tab for the same location in the destination tab bar and bring its window to the foreground; add a new tab if no match exists. This applies to ordinary folders and all special folders, including Control Panel and its sub-items, This PC, Network, and Recycle Bin.

- If multiple tabs match, prefer the active matching tab; otherwise select the leftmost match. Keep existing duplicate tabs.
- Match special folders by identifier or normalized path, not display name. Distinguish Control Panel itself from each of its sub-items.
- Duplicate Tab, adding tabs by dragging, absorbing windows by dragging, and the + button still create new tabs even for matching locations. Dragging from the desktop is also excluded from reuse.
- When a tab-bar Explorer already exists, ordinary folders opened by other applications remain independent windows. Otherwise, select a matching saved tab or add the requested folder, retaining the original Explorer and its selected files.
- Launches without a destination restore the saved tab. Home, Quick Access, and This PC can appear temporarily during startup.
  - When no Explorer window is open and a taskbar left-click opens one, NativeTabBar checks the location again at least 100 ms after detecting the window. Restoration can start if it still shows a default location.
  - When reopening Explorer from an external application, NativeTabBar observes the same default location for at least 250 ms. It restores the saved tab once loading finishes, the selection is empty, and a fresh check confirms the location. It preserves the opened view if a different destination appears, items are selected, or the selection cannot be determined.
  - When a desktop launch initially shows Home, NativeTabBar waits up to three seconds for the destination to appear. It cannot always distinguish explicit Home or This PC requests or destinations that appear after classification. Internal host switches are excluded.

If an ordinary Explorer window has multiple Windows native tabs, only the selected location is imported; there is no bulk import of all native tabs. After navigation and saving succeed, a close request is sent to the source Explorer. On the tested Windows 11 build 26300, only the imported native tab closed, and the other native tab remained in the source window.

Some combinations of special folders and launch methods remain untested.

With an existing tab host, launches from the taskbar, Start menu, other applications, and Explorer folders using "Open in new window" remain independent. The NativeTabBar tab menu also opens an independent window.

## Export and import tab lists

Right-click a tab or the empty tab-bar area and choose **Export tab list...** or **Import tab list...**. The UTF-8 .txt file stores open tab paths, order, duplicates, and the selected index. The first line is active=<zero-based index>, followed by one plain path per line. There is no application-specific header or path= prefix. Exported files are not encrypted.

If startup recovery fails and saving stops, import a valid tab list. NativeTabBar copies existing tab files to `%APPDATA%\NativeTabBar\backup-{GUID}` and resumes automatic saving once the new snapshot is committed. If backup or saving fails, export any tabs you need before exiting.

Choose a file separate from NativeTabBar's own tab and settings files. A successful export can still be too large to import. Both the text file and the encrypted, Base64-encoded snapshot of open tabs must fit within 8 MiB each. If a large list fails to import, keep the original and split a copy into smaller lists. Start each with a valid active= index. Each import replaces the current list.

Import replaces the current tab list. Folder existence and access are not checked in bulk; opening the selected tab uses normal tab selection and error handling. Closed-tab history and settings are retained. A read/format error or cancelled file dialog leaves the list unchanged. Import is disabled while a tab operation is in progress.

## Usage

1. Launch the application (`NativeTabBar.exe`). It will stay resident in the system tray.
2. Open Windows Explorer. The tab bar appears at the top of the window when the first tab is ready.
3. Opening a folder, special item, or shortcut to one from the desktop selects an existing tab for the same location. If no tab matches, a new tab is added.
4. **Tab operations**
   - Use the `+` button on the right to open a folder-picker dialog and add a new tab.
   - Each tab shows a per-path icon, including shell-specific icons for special folders and Control Panel sub-items.
   - Right-click a tab to access actions such as `Duplicate Tab`, `Open in New Window`, `Copy Path`, and `Close`.
   - Click × or choose `Close` to close a tab immediately. When you close the active tab, NativeTabBar checks the tab to its right (or its left if you closed the rightmost tab). If it confirms that the neighboring folder was deleted, it closes that tab too, records it in history, and continues to the next tab.
   - If you delete the folder shown in the active tab, NativeTabBar closes the tab once it confirms the deletion on a fixed local drive. If you navigate up while the folder still exists, the same tab follows Explorer to the parent folder.
   - Closing the last tab hides the bar immediately and closes its Explorer window. NativeTabBar saves the empty tab list and keeps the closed tab in history.
   - Drag a tab outside the tab bar and drop it outside Explorer to reopen that tab as a separate window and close the original tab.
   - A new Explorer opened from the desktop is absorbed after successful navigation; an existing matching tab is selected. Bringing an independent window to the foreground does not absorb it.
5. **Settings**
   - Right-click the background area of the tab bar to change the font size or open the last closed tab. Ctrl+mouse wheel also adjusts the font size.
6. To exit, right-click the task tray icon and choose `Exit`.

## Installation and Uninstallation

The NativeTabBar MSI does not use VBScript. During an upgrade, Windows Installer also runs the old package's uninstall actions. If the installed version uses VBScript, upgrade while VBScript is still available. If disabling it causes error 2738, ask your administrator to restore VBScript temporarily and retry the upgrade.

- During installation and repair, the setup custom action uses MSI UserSID to register startup in the installing user's Run key, even when the helper runs as SYSTEM. With full UI, the application starts when you close the success dialog.
- During uninstallation, the dedicated uninstaller cleans up only the matching auto-start registry entry. The settings file (`settings.xml`) and DPAPI-protected tab history files (`tabs.snapshot.txt` v2 and compatibility `tabs.txt`) are kept under `%APPDATA%\NativeTabBar` as user data.

## Building from source

See [Build, test and packaging instructions](RELEASE.md) for Visual Studio requirements and commands. The [technical specification](spec.md) is available in Japanese.

After builds, tests and packaging finish, you can delete `artifacts/`. Keep `.local-private/` for release packages, regression reports, verified executables and diagnostics. Git ignores both directories.

## License

This project is distributed under the **MIT License**.
For details, see the [LICENSE](LICENSE) file.

## Development: line endings

Save every repository text file with CRLF, preserving its encoding and BOM. This includes source, scripts, configuration and documentation. `.gitattributes` enforces CRLF on checkout and `.editorconfig` sets the editor default; Git stores normalized text with LF internally. Binary files and ignored build outputs are excluded.

```powershell
git config core.hooksPath .githooks
powershell.exe -NoProfile -ExecutionPolicy Bypass -File tools/Check-LineEndings.ps1
```
