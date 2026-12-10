#ifndef XML_FILE_UTIL_H
#define XML_FILE_UTIL_H

#include <functional>
#include <string>

class RageFileBasic;
class XNode;
struct lua_State;

/**
 * @brief Helpers for loading and saving XNode trees as XML.
 *
 * Parsing is done by expat (extern/expat). Files are read in fixed-size chunks
 * straight into expat's buffer, and written through a fixed-size buffer, so
 * neither direction ever holds a second copy of the document in memory. */
namespace XmlFileUtil {
// Load a whole document into `xml`. On failure `xml` is cleared and false is
// returned (after reporting the error). For a path, if the file can't be
// loaded and "<file>.bak" exists, the backup is loaded instead.
bool LoadFromFileShowErrors(XNode& xml, const std::string& file);
bool LoadFromFileShowErrors(XNode& xml, RageFileBasic& f);

// Load from memory. `error_out` is left untouched on success and set to a
// "message at line N, column M" string on failure.
void Load(XNode* node, const std::string& xml, std::string& error_out);

// Serialize without the XML declaration or checksum. Builds the whole result
// in memory: only for small nodes (debugging, Lua, etc). Use SaveToFile* for
// real documents.
std::string GetXML(const XNode* node);

// Stream a document to `f` through a fixed-size buffer. Every write is
// checked. No checksum is appended (the caller owns the stream).
bool SaveToFile(
    const XNode* node, RageFileBasic& f, const std::string& stylesheet = "",
    bool write_tabs = true);

// Crash-safe save to a path: writes "<file>.tmp", checks every write, flushes,
// optionally verifies the bytes on disk, then swaps it into place. Appends a
// CRC32 trailer comment that loaders verify.
bool SaveToFile(
    const XNode* node, const std::string& file,
    const std::string& stylesheet = "", bool write_tabs = true);

struct SaveOptions {
  std::string stylesheet;
  bool write_tabs = true;
  // Append "<!-- crc32:XXXXXXXX -->"; verified by every loader in this file.
  bool checksum = true;
  // Keep the previous version as "<file>.bak" (used as a load fallback).
  bool keep_backup = true;
  // Re-read the temp file and compare size + CRC32 before replacing the
  // original. Costs one extra sequential read; no extra parsing.
  bool verify_after_write = true;
};
bool SaveToFileAtomic(
    const XNode* node, const std::string& file, const SaveOptions& options);

// Streaming load for very large files. Elements at nesting `depth` (root is
// 0, its children are 1, ...) are built one at a time as small XNode trees,
// passed to `on_node`, then freed. Memory is bounded by the largest single
// record, not by the file size. Ancestors above `depth` are not materialized
// (their attributes and text are dropped). Return false from the callback to
// stop early (that is not an error). Returns false and sets `error_out` if
// the file is unreadable, ill-formed, or fails its checksum.
typedef std::function<bool(XNode&)> NodeCallback;
bool LoadStreaming(
    RageFileBasic& f, int depth, const NodeCallback& on_node,
    std::string& error_out);
bool LoadStreamingFromFile(
    const std::string& file, int depth, const NodeCallback& on_node,
    std::string& error_out);

void AnnotateXNodeTree(XNode* node, const std::string& file);
void CompileXNodeTree(XNode* node, const std::string& file);
XNode* XNodeFromTable(lua_State* L);

void MergeIniUnder(XNode* from, XNode* to);
}  // namespace XmlFileUtil

#endif

/**
 * @file
 * @author Chris Danford (c) 2001-2004
 * @section LICENSE
 * All rights reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the
 * "Software"), to deal in the Software without restriction, including
 * without limitation the rights to use, copy, modify, merge, publish,
 * distribute, and/or sell copies of the Software, and to permit persons to
 * whom the Software is furnished to do so, provided that the above
 * copyright notice(s) and this permission notice appear in all copies of
 * the Software and that both the above copyright notice(s) and this
 * permission notice appear in supporting documentation.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
 * OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT OF
 * THIRD PARTY RIGHTS. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR HOLDERS
 * INCLUDED IN THIS NOTICE BE LIABLE FOR ANY CLAIM, OR ANY SPECIAL INDIRECT
 * OR CONSEQUENTIAL DAMAGES, OR ANY DAMAGES WHATSOEVER RESULTING FROM LOSS
 * OF USE, DATA OR PROFITS, WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE OR
 * OTHER TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION WITH THE USE OR
 * PERFORMANCE OF THIS SOFTWARE.
 */
