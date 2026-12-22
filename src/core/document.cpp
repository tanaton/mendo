#include "document.h"
#include "document_utils.h"
#include "file_io.h"
#include "profiler.h"
#include <windows.h>
#include <algorithm>
#include <cassert>
#include <string>

namespace reserved_memory {

void* Reserve(size_t bytes) noexcept
{
    return VirtualAlloc(nullptr, bytes, MEM_RESERVE, PAGE_NOACCESS);
}

bool Commit(void* p, size_t bytes) noexcept
{
    return bytes == 0 || VirtualAlloc(p, bytes, MEM_COMMIT, PAGE_READWRITE) != nullptr;
}

void Decommit(void* p, size_t bytes) noexcept
{
    if (bytes > 0) {
        VirtualFree(p, bytes, MEM_DECOMMIT);
    }
}

void Release(void* p) noexcept
{
    if (p) {
        VirtualFree(p, 0, MEM_RELEASE);
    }
}

} // namespace reserved_memory

Document Document::FromNormalizedMarkdown(std::string text, std::wstring_view path, std::stop_token stop_token)
{
    MENDO_PROFILE("Document::FromNormalizedMarkdown");
    assert(std::string_view{ text }.find_first_of(std::string_view{ "\r\0", 2 }) == std::string_view::npos);
    Document doc;
    doc.file_path_ = path;
    doc.cached_directory_ = path_util::ParentDirectory(path);
    auto data = std::make_shared<DocumentData>(std::move(text));
    data->parsed = ParseMarkdown(data->raw, std::move(stop_token));
    doc.data_ = std::move(data);
    return doc;
}

Document Document::FromMarkdown(std::string utf8, std::wstring_view path)
{
    NormalizeSource(utf8);
    return FromNormalizedMarkdown(std::move(utf8), path);
}

bool Document::HasBackingFile() const noexcept
{
    return !file_path_.empty() && !IsEmbeddedPath(file_path_);
}

int Document::FindAnchorIndex(std::string_view anchor)
{
    if (anchor.empty()) {
        return -1;
    }
    // 割り当てるアンカーは小文字なので query 側だけ畳む。
    const auto key = ToLowerAnchorCopy(anchor);
    const NodeIndices& indices = Storage().indices;
    if (const int footnote = FindFootnoteAnchor(key, indices.footnote_def_indices, indices.footnote_refs); footnote >= 0) {
        return footnote;
    }
    if (!anchor_index_) {
        anchor_index_ = std::make_unique<HeadingAnchorIndex>();
    }
    auto& index = *anchor_index_;
    if (const int found = index.Find(key); found >= 0) {
        return found;
    }
    // 割り当て済みのアンカーは後の見出しで変わらないので、前回の続きから延ばせばよい。
    index.Reserve(indices.toc_entries.size());
    std::string scratch;
    for (size_t i = index.heading_count(); i < indices.toc_entries.size(); ++i) {
        const int node_index = indices.toc_entries[i].node_index;
        // 絵文字の短縮名のある見出しは、置き換える前の文字から作る。
        const auto named = std::ranges::lower_bound(indices.heading_anchor_texts, node_index, {}, &HeadingAnchorText::node_index);
        const bool has_shortcode = named != indices.heading_anchor_texts.end() && named->node_index == node_index;
        const std::string_view text = has_shortcode ? named->text : TextWithoutImages(GetNodes()[node_index], scratch);
        if (index.Add(text, node_index) == key) {
            return node_index;
        }
    }
    return -1;
}
