bool TabTitle(std::wstring_view path, TitleText& result) {
    TitleText trimmed;
    std::wstring_view fallback;
    if (path.rfind(L"::", 0) == 0 || path.rfind(L"shell:", 0) == 0) {
        fallback = UiText(L"フォルダー", L"Folder");
    } else {
        auto folder = path;
        while (folder.size() > 3 && folder.back() == L'\\') folder.remove_suffix(1);
        if (!trimmed.Assign(folder)) return false;
        const wchar_t* leaf = PathFindFileNameW(trimmed.c_str());
        fallback = leaf && *leaf ? std::wstring_view(leaf) : trimmed.View();
    }
    return g_state ? g_state->shellExplorer.GetDisplayTitle(path, fallback, result) : result.Assign(fallback);
}

bool DeeperTabTitle(std::wstring_view path, TitleText& text) {
    if (path.empty() || path.rfind(L"::", 0) == 0 || path.rfind(L"shell:", 0) == 0) return true;
    auto title = text.View();
    size_t skip = 0;
    bool inSegment = false;
    for (auto c : title) {
        if (c == L'\\') inSegment = false;
        else if (!inSegment) { ++skip; inSegment = true; }
    }
    const bool unc = path.rfind(L"\\\\", 0) == 0;
    while (!path.empty()) {
        while (!path.empty() && path.back() == L'\\') path.remove_suffix(1);
        if (path.empty()) break;
        const size_t slash = path.find_last_of(L'\\');
        const size_t first = slash == path.npos ? 0 : slash + 1;
        const std::wstring_view segment(path.data() + first, path.size() - first);
        path.remove_suffix(segment.size());
        if (!skip) {
            const bool root = unc && path.find_first_not_of(L'\\') == path.npos;
            return text.AssignParts({root ? L"\\\\" : L"", segment, L"\\", title});
        }
        --skip;
    }
    return true;
}

bool ShortenTabTitle(TitleText& text) {
    const auto title = text.View();
    if (title.size() <= 30 || title.rfind(L"::", 0) == 0 || title.rfind(L"shell:", 0) == 0) return true;
    size_t slash = title.find_last_of(L'\\');
    if (slash != title.npos && slash + 1 < title.size()) {
        size_t root = 0;
        if (title[1] == L':' && title[2] == L'\\') root = 3;
        else if (title.rfind(L"\\\\", 0) == 0) {
            size_t server = title.find(L'\\', 2);
            if (server != title.npos) root = server + 1;
        } else if (title.front() == L'\\') root = 1;
        const size_t leafLength = title.size() - slash - 1;
        if (root && root + 4 + leafLength <= 30)
            return text.AssignParts({{title.data(), root}, L"...\\", {title.data() + slash + 1, leafLength}});
    }
    size_t prefix = 10, suffix = title.size() - 17;
    const auto splitsPair = [&](size_t i) {
        return title[i-1] >= 0xd800 && title[i-1] <= 0xdbff && title[i] >= 0xdc00 && title[i] <= 0xdfff;
    };
    if (splitsPair(prefix)) --prefix;
    if (splitsPair(suffix)) ++suffix;
    return text.AssignParts({{title.data(), prefix}, L"...", {title.data() + suffix, title.size() - suffix}});
}

bool TitleKey(std::wstring_view input, TitleText& key) {
    wchar_t* text = key.Allocate(input.size());
    if (!text) return false;
    if (!input.empty()) {
        memcpy(text, input.data(), input.size() * sizeof(wchar_t));
        CharLowerBuffW(text, static_cast<DWORD>(input.size()));
    }
    return true;
}

template<class Paths>
bool FormatTabTitles(const Paths& paths, const TitleList& source, TitleList& result) {
    const size_t count = paths.size();
    TitleList labels, keys;
    if (!labels.Allocate(count) || !keys.Allocate(count)) return false;
    if (!count) { result = {}; return true; }
    struct Group { bool expand = false; size_t leader = 0; size_t ordinal = 0; };
    std::unique_ptr<Group[]> groups(new (std::nothrow_t{}) Group[count]);
    std::unique_ptr<size_t[]> order(new (std::nothrow_t{}) size_t[count]);
    if (!groups || !order) return false;
    for (size_t i = 0; i < count; ++i) {
        labels[i] = source[i];
        order[i] = i;
        if (!TitleKey(labels[i].View(), keys[i])) return false;
    }
    const auto sortKeys = [&] {
        std::sort(order.get(), order.get() + count, [&](size_t a, size_t b) {
            return keys[a].View() < keys[b].View();
        });
    };
    const auto groupEnd = [&](size_t first) {
        size_t last = first + 1;
        while (last < count && keys[order[first]].View() == keys[order[last]].View()) ++last;
        return last;
    };
    sortKeys();
    for (size_t first = 0; first < count;) {
        const size_t last = groupEnd(first);
        if (last - first > 1) {
            TitleText pathKey;
            if (!TitleKey(paths[order[first]], pathKey)) return false;
            for (size_t j = first + 1; j < last; ++j) {
                TitleText other;
                if (!TitleKey(paths[order[j]], other)) return false;
                if (pathKey.View() == other.View()) continue;
                for (size_t k = first; k < last; ++k) groups[order[k]].expand = true;
                break;
            }
        }
        first = last;
    }
    for (int round = 0; round < 10; ++round) {
        bool changed = false;
        for (size_t first = 0; first < count;) {
            const size_t last = groupEnd(first);
            size_t participants = 0;
            for (size_t j = first; j < last; ++j) participants += groups[order[j]].expand;
            if (participants > 1) {
                for (size_t j = first; j < last; ++j) {
                    const size_t i = order[j];
                    if (!groups[i].expand) continue;
                    TitleText next = labels[i], key;
                    if (!DeeperTabTitle(paths[i], next) || !TitleKey(next.View(), key)) return false;
                    if (key.View() == keys[i].View()) continue;
                    labels[i] = std::move(next);
                    keys[i] = std::move(key);
                    changed = true;
                }
            }
            first = last;
        }
        if (!changed) break;
        sortKeys();
    }
    for (size_t i = 0; i < count; ++i)
        if (!ShortenTabTitle(labels[i]) || !TitleKey(labels[i].View(), keys[i])) return false;
    sortKeys();
    for (size_t first = 0; first < count;) {
        const size_t last = groupEnd(first);
        for (size_t j = first; j < last; ++j) groups[order[j]].leader = last - first > 1 ? order[first] : count;
        first = last;
    }
    // Each original spelling owns an ordinal sequence. Reserve all literal labels.
    for (size_t i = 0; i < count; ++i) {
        if (groups[i].leader == count) continue;
        size_t& ordinal = groups[groups[i].leader].ordinal;
        for (;;) {
            wchar_t prefix[32];
            if (!native_tabbar::FormatWide(prefix, L"(%llu)", static_cast<unsigned long long>(++ordinal))) return false;
            TitleText key;
            if (!key.AssignParts({prefix, keys[i].View()})) return false;
            const auto found = std::lower_bound(order.get(), order.get() + count, key.View(),
                [&](size_t index, std::wstring_view value) { return keys[index].View() < value; });
            if (found != order.get() + count && keys[*found].View() == key.View()) continue;
            if (!labels[i].AssignParts({prefix, labels[i].View()})) return false;
            break;
        }
    }
    result = std::move(labels);
    return true;
}

bool SameTitles(const TitleList& a, const TitleList& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) if (a[i].View() != b[i].View()) return false;
    return true;
}

template<class Paths>
bool TabTitles(const Paths& paths, TitleCache* cache, TitleList& output) {
    TitleCache next;
    if (!next.sourceTitles.Allocate(paths.size())) return false;
    bool match = cache && cache->paths.size() == paths.size();
    for (size_t i = 0; i < paths.size(); ++i) {
        if (!TabTitle(paths[i], next.sourceTitles[i])) return false;
        if (match && cache->paths[i].View() != paths[i]) match = false;
    }
    if (match && SameTitles(cache->sourceTitles, next.sourceTitles)) { output = cache->labels; return true; }
    if (!FormatTabTitles(paths, next.sourceTitles, next.labels)) return false;
    if (cache) {
        if (!next.paths.Allocate(paths.size())) return false;
        for (size_t i = 0; i < paths.size(); ++i) if (!next.paths[i].Assign(paths[i])) return false;
    }
    output = next.labels;
    if (cache) *cache = std::move(next);
    return true;
}

bool LayoutTitles(size_t count, TitleList& result) {
    if (!g_state || DisplayedTabPaths().size() != count) return result.Allocate(count);
    return TabTitles(DisplayedTabPaths(), &g_state->titleCache, result);
}

bool MeasuredTabWidths(const TitleList& titles, int dpi, WidthList& measured) {
    WidthCache* cache = g_state ? &g_state->widthCache : nullptr;
    const LOGFONTW requested = TabFont(dpi);
    if (cache && cache->dpi == dpi && memcmp(&cache->font, &requested, sizeof(requested)) == 0 && SameTitles(cache->titles, titles)) {
        measured = cache->widths;
        return true;
    }
    if (!measured.Allocate(titles.size())) return false;
    HDC dc = GetDC(nullptr);
    HFONT font = CreateFontIndirectW(&requested);
    HGDIOBJ previous = dc && font ? SelectObject(dc, font) : nullptr;
    bool complete = previous && previous != HGDI_ERROR;
    for (size_t i = 0; i < titles.size(); ++i) {
        auto title = titles[i].View();
        SIZE extent{};
        if (!complete || !GetTextExtentPoint32W(dc, title.empty() ? L"" : title.data(), static_cast<int>(title.size()), &extent))
            complete = false;
        // Match the 28/24 DIP paint insets and leave a small glyph overhang margin.
        measured[i] = max(ScaleForDpi(96, dpi), extent.cx + ScaleForDpi(56, dpi));
    }
    if (previous && previous != HGDI_ERROR) SelectObject(dc, previous);
    if (font) DeleteObject(font);
    if (dc) ReleaseDC(nullptr, dc);
    if (!cache) return true;
    cache->dpi = 0; // Retry after a temporary GDI failure or an interrupted cache update.
    if (complete) {
        cache->titles = titles;
        cache->font = requested;
        cache->dpi = dpi;
    }
    cache->widths = measured;
    return true;
}

HICON TabIcon(std::wstring_view path) {
    auto previousEntry = g_state->tabIcons.find(path);
    if (previousEntry && GetTickCount64() - previousEntry->completed < 30000) return previousEntry->icon;
    const bool special = path.rfind(L"::", 0) == 0 || path.rfind(L"shell:", 0) == 0;
    const bool local = native_tabbar::IsFixedDrivePath(path);
    std::wstring_view key = special || local ? path : L"folder";
    if (local && native_tabbar::IsExtendedDrivePath(path)) key.remove_prefix(4);
    if (key != path) {
        previousEntry = g_state->tabIcons.find(key);
        if (previousEntry && GetTickCount64() - previousEntry->completed < 30000) return previousEntry->icon;
    }
    const HICON previous = previousEntry ? previousEntry->icon : nullptr;
    ULONGLONG completed = 0;
    TitleText bytes;
    g_state->shellExplorer.GetIconResource(key, bytes, &completed);
    const auto resource = bytes.View();
    if (previous && resource == previousEntry->resource.View()) {
        previousEntry->completed = completed;
        return previous;
    }
    if (resource.size() * sizeof(wchar_t) < sizeof(BITMAPINFOHEADER)) return previous;
    BITMAPINFOHEADER header{};
    memcpy(&header, resource.data(), sizeof(header));
    if (header.biSize != sizeof(header) || header.biWidth <= 0 || header.biWidth > 256 ||
        header.biHeight <= 0 || header.biHeight > 512 || (header.biHeight % 2) != 0 ||
        header.biBitCount != 32 || header.biPlanes != 1 || header.biCompression != BI_RGB) return previous;
    size_t expected = sizeof(header) + header.biWidth * (header.biHeight / 2) * 4 +
        ((header.biWidth + 31) / 32) * 4 * (header.biHeight / 2);
    if (expected != resource.size() * sizeof(wchar_t)) return previous;
    HICON icon = CreateIconFromResourceEx(reinterpret_cast<BYTE*>(const_cast<wchar_t*>(resource.data())), static_cast<DWORD>(expected),
        TRUE, 0x00030000, ScaleForDpi(16, GetDpiForWindow(g_state->tabBar)), ScaleForDpi(16, GetDpiForWindow(g_state->tabBar)), LR_DEFAULTCOLOR);
    if (!icon) return previous;
    auto slot = previousEntry ? previousEntry : g_state->tabIcons.GetOrAdd(key);
    if (!slot) { DestroyIcon(icon); return previous; }
    if (slot->icon) DestroyIcon(slot->icon);
    slot->icon = icon;
    slot->completed = completed;
    slot->resource = std::move(bytes);
    return icon;
}
