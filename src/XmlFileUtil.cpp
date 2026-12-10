#include "XmlFileUtil.h"

#include <expat.h>

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "LuaManager.h"
#include "RageFile.h"
#include "RageFileDriverMemory.h"
#include "RageFileManager.h"
#include "RageUtil.h"
#include "XmlFile.h"
#include "global.h"

// ---------------------------------------------------------------------------
// Shared helpers
// ---------------------------------------------------------------------------
namespace {

// Size of every read and write issued to the file layer, and of the buffer
// handed to expat. Peak parser memory is this plus the DOM being built.
const size_t kIoChunk = 64 * 1024;

// expat itself is not recursive, but XNode's destructor/copy and the writer
// below are. Cap nesting so hostile input can't overflow the stack.
const size_t kMaxDepth = 1024;

const char kChecksumPrefix[] = "<!-- crc32:";
const char kChecksumSuffix[] = " -->";

struct Crc32Table {
  uint32_t t[8][256];
  Crc32Table() {
    for (uint32_t i = 0; i < 256; ++i) {
      uint32_t c = i;
      for (int k = 0; k < 8; ++k) {
        c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
      }
      t[0][i] = c;
    }
    for (uint32_t i = 0; i < 256; ++i) {
      for (int k = 1; k < 8; ++k) {
        t[k][i] = (t[k - 1][i] >> 8) ^ t[0][t[k - 1][i] & 0xFF];
      }
    }
  }
};

// Incremental CRC-32 (IEEE, same as zlib), slice-by-8. Start with 0, feed the
// result back in. Endian-independent.
uint32_t Crc32Update(uint32_t crc, const void* data, size_t n) {
  static const Crc32Table table;
  const uint32_t (*t)[256] = table.t;
  const unsigned char* p = static_cast<const unsigned char*>(data);
  crc = ~crc;
  while (n >= 8) {
    const uint32_t a =
        crc ^
        (static_cast<uint32_t>(p[0]) | static_cast<uint32_t>(p[1]) << 8 |
         static_cast<uint32_t>(p[2]) << 16 | static_cast<uint32_t>(p[3]) << 24);
    const uint32_t b =
        static_cast<uint32_t>(p[4]) | static_cast<uint32_t>(p[5]) << 8 |
        static_cast<uint32_t>(p[6]) << 16 | static_cast<uint32_t>(p[7]) << 24;
    crc = t[7][a & 0xFF] ^ t[6][(a >> 8) & 0xFF] ^ t[5][(a >> 16) & 0xFF] ^
          t[4][a >> 24] ^ t[3][b & 0xFF] ^ t[2][(b >> 8) & 0xFF] ^
          t[1][(b >> 16) & 0xFF] ^ t[0][b >> 24];
    p += 8;
    n -= 8;
  }
  while (n-- > 0) {
    crc = t[0][(crc ^ *p++) & 0xFF] ^ (crc >> 8);
  }
  return ~crc;
}

// Length of the valid UTF-8 sequence at p (1 for ASCII), or 0 if invalid.
// Rejects overlongs, surrogates, > U+10FFFF, and U+FFFE/U+FFFF, i.e. exactly
// what expat refuses to read back.
size_t Utf8SequenceLength(const unsigned char* p, size_t avail) {
  const unsigned char c = p[0];
  size_t len;
  uint32_t cp;
  if (c < 0x80) {
    return 1;
  } else if (c >= 0xC2 && c <= 0xDF) {
    len = 2;
    cp = c & 0x1F;
  } else if (c >= 0xE0 && c <= 0xEF) {
    len = 3;
    cp = c & 0x0F;
  } else if (c >= 0xF0 && c <= 0xF4) {
    len = 4;
    cp = c & 0x07;
  } else {
    return 0;
  }
  if (avail < len) {
    return 0;
  }
  for (size_t i = 1; i < len; ++i) {
    if ((p[i] & 0xC0) != 0x80) {
      return 0;
    }
    cp = (cp << 6) | (p[i] & 0x3F);
  }
  if (len == 3 && cp < 0x800) {
    return 0;
  }
  if (len == 4 && (cp < 0x10000 || cp > 0x10FFFF)) {
    return 0;
  }
  if (cp >= 0xD800 && cp <= 0xDFFF) {
    return 0;
  }
  if (cp == 0xFFFE || cp == 0xFFFF) {
    return 0;
  }
  return len;
}

// ---------------------------------------------------------------------------
// Writing
// ---------------------------------------------------------------------------

/* Fixed-size write buffer over a RageFileBasic. Every write to the file is
 * checked (including short writes); after the first failure all further
 * output is dropped and ok() stays false. Tracks the CRC32 and length of the
 * bytes that actually reached the file. */
class BufferedWriter {
 public:
  explicit BufferedWriter(RageFileBasic& f) : f_(f) {
    buf_.reserve(kIoChunk + 16);
  }

  bool ok() const { return ok_; }
  const std::string& error() const { return error_; }
  // Only meaningful right after FlushBuffer().
  uint32_t crc() const { return crc_; }
  uint64_t bytes() const { return bytes_; }

  void Write(const char* p, size_t n) {
    if (!ok_ || n == 0) {
      return;
    }
    if (buf_.size() + n <= kIoChunk) {
      buf_.append(p, n);
      return;
    }
    if (!FlushBuffer()) {
      return;
    }
    while (n >= kIoChunk && ok_) {
      WriteRaw(p, kIoChunk);
      p += kIoChunk;
      n -= kIoChunk;
    }
    if (n > 0 && ok_) {
      buf_.append(p, n);
    }
  }
  void Write(const char* s) { Write(s, std::strlen(s)); }
  void Write(const std::string& s) { Write(s.data(), s.size()); }
  void Tabs(int n) {
    for (int i = 0; i < n; ++i) {
      Write("\t", 1);
    }
  }

  /* Write `s` as XML character data or an attribute value. Escapes the five
   * predefined entities, and also makes sure what we emit can be read back by
   * a strict parser: control characters and invalid UTF-8 (which would make
   * the whole file unloadable) become U+FFFD, and in attributes tab/CR/LF are
   * written as character references so they survive attribute-value
   * normalization. */
  void WriteEscaped(const std::string& s, bool attribute) {
    const unsigned char* p = reinterpret_cast<const unsigned char*>(s.data());
    const size_t n = s.size();
    size_t run_start = 0;
    size_t i = 0;
    while (i < n) {
      const unsigned char c = p[i];
      if (c >= 0x20 && c < 0x80 && c != '&' && c != '<' && c != '>' &&
          c != '"' && c != '\'') {
        ++i;
        continue;
      }
      if (c >= 0x80) {
        const size_t len = Utf8SequenceLength(p + i, n - i);
        if (len != 0) {
          i += len;
          continue;
        }
      }
      // Flush the pending run of safe bytes, then handle this byte.
      Write(reinterpret_cast<const char*>(p) + run_start, i - run_start);
      switch (c) {
        case '&':
          Write("&amp;");
          break;
        case '<':
          Write("&lt;");
          break;
        case '>':
          Write("&gt;");
          break;
        case '"':
          Write("&quot;");
          break;
        case '\'':
          Write("&apos;");
          break;
        case '\t':
          Write(attribute ? "&#9;" : "\t");
          break;
        case '\n':
          Write(attribute ? "&#10;" : "\n");
          break;
        case '\r':
          Write("&#13;");
          break;
        default:
          Write("\xEF\xBF\xBD");  // U+FFFD
          break;
      }
      ++i;
      run_start = i;
    }
    Write(reinterpret_cast<const char*>(p) + run_start, n - run_start);
  }

  bool FlushBuffer() {
    if (ok_ && !buf_.empty()) {
      WriteRaw(buf_.data(), buf_.size());
      buf_.clear();
    }
    return ok_;
  }

 private:
  void WriteRaw(const char* p, size_t n) {
    const int written = f_.Write(p, n);
    if (written < 0 || static_cast<size_t>(written) != n) {
      ok_ = false;
      error_ = written < 0 ? f_.GetError() : std::string("short write");
      if (error_.empty()) {
        error_ = "write failed";
      }
      return;
    }
    crc_ = Crc32Update(crc_, p, n);
    bytes_ += n;
  }

  RageFileBasic& f_;
  std::string buf_;
  bool ok_ = true;
  std::string error_;
  uint32_t crc_ = 0;
  uint64_t bytes_ = 0;
};

// Same layout the old writer produced (CRLF line breaks, tab indentation,
// single-quoted attributes), minus the per-node temporary strings.
void WriteNode(
    const XNode* node, BufferedWriter& w, bool write_tabs, int& tab_base) {
  w.Write("\r\n");
  if (write_tabs) {
    w.Tabs(tab_base);
  }

  w.Write("<");
  w.Write(node->GetName());

  std::string value;  // reused across attributes
  FOREACH_CONST_Attr(node, p) {
    if (p->first == XNode::kTextAttribute) {
      continue;
    }
    value.clear();
    p->second->GetValue(value);
    w.Write(" ");
    w.Write(p->first);
    w.Write("='");
    w.WriteEscaped(value, true);
    w.Write("'");
  }

  const XNodeValue* text = node->GetAttr(XNode::kTextAttribute);
  if (node->ChildrenEmpty() && text == nullptr) {
    w.Write("/>");
    return;
  }

  w.Write(">");
  if (!node->ChildrenEmpty()) {
    tab_base++;
  }

  FOREACH_CONST_Child(node, child) {
    WriteNode(child, w, write_tabs, tab_base);
    if (!w.ok()) {
      return;
    }
  }

  if (text != nullptr) {
    value.clear();
    text->GetValue(value);
    // The loader gives every non-self-closing element an (often empty) text
    // attribute; don't emit a blank indented line for those.
    if (!value.empty() || node->ChildrenEmpty()) {
      if (!node->ChildrenEmpty()) {
        w.Write("\r\n");
        if (write_tabs) {
          w.Tabs(tab_base);
        }
      }
      w.WriteEscaped(value, false);
    }
  }

  if (!node->ChildrenEmpty()) {
    w.Write("\r\n");
    if (write_tabs) {
      w.Tabs(tab_base - 1);
    }
  }
  w.Write("</");
  w.Write(node->GetName());
  w.Write(">");

  if (!node->ChildrenEmpty()) {
    tab_base--;
  }
}

struct WriteResult {
  uint32_t crc = 0;
  uint64_t bytes = 0;
  std::string error;
};

// Stream the whole document to f. Returns false on any failed write/flush.
bool WriteDocument(
    const XNode* node, RageFileBasic& f, const std::string& stylesheet,
    bool write_tabs, bool checksum, WriteResult* result) {
  BufferedWriter w(f);
  w.Write("<?xml version=\"1.0\" encoding=\"UTF-8\" ?>\n");
  if (!stylesheet.empty()) {
    w.Write("<?xml-stylesheet type=\"text/xsl\" href=\"");
    w.WriteEscaped(stylesheet, true);
    w.Write("\"?>\n");
  }
  int tab_base = 0;
  WriteNode(node, w, write_tabs, tab_base);
  w.Write("\n");

  if (checksum && w.FlushBuffer()) {
    char trailer[64];
    snprintf(
        trailer, sizeof(trailer), "%s%08x%s\n", kChecksumPrefix,
        static_cast<unsigned>(w.crc()), kChecksumSuffix);
    w.Write(trailer);
  }

  bool ok = w.FlushBuffer();
  if (ok && f.Flush() == -1) {
    ok = false;
    if (result != nullptr) {
      result->error = f.GetError();
    }
  }
  if (result != nullptr) {
    if (!w.ok()) {
      result->error = w.error();
    }
    result->crc = w.crc();
    result->bytes = w.bytes();
  }
  return ok && w.ok();
}

// Re-read `path` and compare length and CRC32 against what was written.
bool VerifyWrittenFile(
    const std::string& path, const WriteResult& expected, std::string& error) {
  RageFile f;
  if (!f.Open(path, RageFile::READ)) {
    error = "couldn't reopen for verification: " + f.GetError();
    return false;
  }
  std::vector<char> buf(kIoChunk);
  uint32_t crc = 0;
  uint64_t total = 0;
  for (;;) {
    const int n = f.Read(buf.data(), buf.size());
    if (n < 0) {
      error = "read error during verification: " + f.GetError();
      return false;
    }
    if (n == 0) {
      break;
    }
    crc = Crc32Update(crc, buf.data(), static_cast<size_t>(n));
    total += static_cast<uint64_t>(n);
  }
  if (total != expected.bytes || crc != expected.crc) {
    error = ssprintf(
        "verification failed: wrote %llu bytes (crc %08x), read back %llu "
        "bytes (crc %08x)",
        static_cast<unsigned long long>(expected.bytes),
        static_cast<unsigned>(expected.crc),
        static_cast<unsigned long long>(total), static_cast<unsigned>(crc));
    return false;
  }
  return true;
}

// ---------------------------------------------------------------------------
// Reading
// ---------------------------------------------------------------------------

/* Verifies the optional trailing "<!-- crc32:XXXXXXXX -->" comment without
 * buffering the file: only the last few bytes are held back from the running
 * CRC, so when the stream ends the trailer is in `tail_` and the CRC of
 * everything before it is already known. */
class TrailerChecker {
 public:
  void Update(const void* data, size_t n) {
    tail_.append(static_cast<const char*>(data), n);
    if (tail_.size() > kTailSize) {
      const size_t drop = tail_.size() - kTailSize;
      crc_ = Crc32Update(crc_, tail_.data(), drop);
      tail_.erase(0, drop);
    }
  }

  // True if there is no trailer or it matches. Files without a trailer
  // (older saves, hand-written XML) are accepted unverified.
  bool Check(std::string& error) const {
    const size_t prefix_len = sizeof(kChecksumPrefix) - 1;
    const size_t suffix_len = sizeof(kChecksumSuffix) - 1;
    const size_t pos = tail_.rfind(kChecksumPrefix);
    if (pos == std::string::npos) {
      return true;
    }
    const size_t hex = pos + prefix_len;
    if (tail_.size() < hex + 8 + suffix_len ||
        tail_.compare(hex + 8, suffix_len, kChecksumSuffix) != 0) {
      return true;
    }
    for (size_t i = 0; i < 8; ++i) {
      if (!std::isxdigit(static_cast<unsigned char>(tail_[hex + i]))) {
        return true;
      }
    }
    for (size_t i = hex + 8 + suffix_len; i < tail_.size(); ++i) {
      if (!std::isspace(static_cast<unsigned char>(tail_[i]))) {
        return true;  // the comment isn't the last thing in the file
      }
    }
    const uint32_t expected = static_cast<uint32_t>(
        std::strtoul(tail_.substr(hex, 8).c_str(), nullptr, 16));
    const uint32_t actual = Crc32Update(crc_, tail_.data(), pos);
    if (expected != actual) {
      error = ssprintf(
          "checksum mismatch (stored %08x, computed %08x): file is corrupt "
          "or was truncated",
          static_cast<unsigned>(expected), static_cast<unsigned>(actual));
      return false;
    }
    return true;
  }

 private:
  static const size_t kTailSize = 64;
  uint32_t crc_ = 0;
  std::string tail_;
};

// expat 2.10 deprecated the int/long position getters in favor of 64-bit ones.
// Use whichever the bundled expat provides.
#if XML_MAJOR_VERSION > 2 || (XML_MAJOR_VERSION == 2 && XML_MINOR_VERSION >= 10)
inline uint64_t ExpatByteCount(XML_Parser p) {
  return static_cast<uint64_t>(XML_GetCurrentByteCount64(p));
}
inline uint64_t ExpatLine(XML_Parser p) {
  return static_cast<uint64_t>(XML_GetCurrentLineNumber64(p));
}
inline uint64_t ExpatColumn(XML_Parser p) {
  return static_cast<uint64_t>(XML_GetCurrentColumnNumber64(p));
}
#else
inline uint64_t ExpatByteCount(XML_Parser p) {
  return static_cast<uint64_t>(XML_GetCurrentByteCount(p));
}
inline uint64_t ExpatLine(XML_Parser p) {
  return static_cast<uint64_t>(XML_GetCurrentLineNumber(p));
}
inline uint64_t ExpatColumn(XML_Parser p) {
  return static_cast<uint64_t>(XML_GetCurrentColumnNumber(p));
}
#endif

/* Receives expat's SAX events and builds XNodes. Iterative (an explicit frame
 * stack), so document depth never touches the C++ stack.
 *
 * Whole-document mode: the root element fills `root` itself and the tree is
 * built in full.
 * Streaming mode: elements shallower than stream_depth are only tracked, not
 * built; each element at stream_depth is built, handed to the callback, and
 * freed.
 *
 * Text rules (compatible with the old parser): the node's text is the first
 * non-empty, whitespace-trimmed run of character data, stored in
 * XNode::kTextAttribute. Elements written as <a></a> additionally get an
 * empty text attribute (as before); <a/> does not. Comments, processing
 * instructions and the DOCTYPE are ignored. */
class XmlBuilder {
 public:
  XmlBuilder(
      XNode* root, int stream_depth, const XmlFileUtil::NodeCallback* callback)
      : root_(root), stream_depth_(stream_depth), callback_(callback) {}

  ~XmlBuilder() {
    for (size_t i = 0; i < frames_.size(); ++i) {
      if (frames_[i].owned) {
        delete frames_[i].node;
      }
    }
  }

  void Attach(XML_Parser parser) {
    parser_ = parser;
    XML_SetUserData(parser, this);
    XML_SetElementHandler(parser, &StartThunk, &EndThunk);
    XML_SetCharacterDataHandler(parser, &TextThunk);
  }

  bool failed() const { return failed_; }
  bool stopped_by_callback() const { return stopped_; }
  const std::string& error() const { return error_; }

 private:
  struct Frame {
    XNode* node = nullptr;  // null: ancestor above stream_depth, not built
    bool owned = false;     // we must delete it (streamed record)
    bool need_text = true;  // no text attribute stored yet
    std::string text;       // pending character data
  };

  static void XMLCALL
  StartThunk(void* ud, const XML_Char* name, const XML_Char** atts) {
    static_cast<XmlBuilder*>(ud)->Start(name, atts);
  }
  static void XMLCALL EndThunk(void* ud, const XML_Char* name) {
    static_cast<XmlBuilder*>(ud)->End(name);
  }
  static void XMLCALL TextThunk(void* ud, const XML_Char* s, int len) {
    static_cast<XmlBuilder*>(ud)->Text(s, len);
  }

  bool Aborted() const { return failed_ || stopped_; }

  void Fail(const std::string& message) {
    if (error_.empty()) {
      error_ = message;
    }
    failed_ = true;
    XML_StopParser(parser_, XML_FALSE);
  }

  static bool IsSpace(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
  }

  // Store the pending text as the node's text if it's non-empty after
  // trimming. Called when a child starts and when the element ends.
  void FinalizeText(Frame& fr) {
    if (fr.node == nullptr || !fr.need_text) {
      return;
    }
    size_t end = fr.text.size();
    while (end > 0 && IsSpace(fr.text[end - 1])) {
      --end;
    }
    if (end > 0) {
      fr.text.resize(end);
      fr.node->AppendAttr(XNode::kTextAttribute)->SetValue(fr.text);
      fr.need_text = false;
    }
    fr.text.clear();
    if (fr.text.capacity() > kIoChunk) {
      std::string().swap(fr.text);
    }
  }

  void Start(const XML_Char* name, const XML_Char** atts) {
    if (Aborted()) {
      return;
    }
    try {
      const size_t depth = frames_.size();
      if (depth >= kMaxDepth) {
        Fail("elements are nested too deeply");
        return;
      }
      if (!frames_.empty()) {
        FinalizeText(frames_.back());
      }

      const bool streaming = callback_ != nullptr;
      const bool build = !streaming || static_cast<int>(depth) >= stream_depth_;

      XNode* parent = frames_.empty() ? nullptr : frames_.back().node;
      Frame fr;
      if (build) {
        if (!streaming && depth == 0) {
          fr.node = root_;
          fr.node->Clear();
          fr.node->SetName(name);
        } else {
          fr.node = new XNode(std::string(name));
          if (parent != nullptr) {
            parent->AppendChild(fr.node);  // parent owns it
          } else {
            fr.owned = true;  // streamed record root: we own it
          }
        }
      }
      frames_.push_back(std::move(fr));

      XNode* node = frames_.back().node;
      if (node != nullptr) {
        for (const XML_Char** a = atts; a[0] != nullptr; a += 2) {
          node->AppendAttr(a[0])->SetValue(std::string(a[1]));
        }
      }
    } catch (...) {
      Fail("out of memory or internal error while building the tree");
    }
  }

  void End(const XML_Char*) {
    if (Aborted() || frames_.empty()) {
      return;
    }
    try {
      Frame& fr = frames_.back();
      if (fr.node != nullptr) {
        FinalizeText(fr);
        /* For <a/> expat reports the end event with a byte count of 0 (there
         * is no end tag in the input); for <a></a> it is the length of
         * "</a>". */
        if (fr.node->GetAttr(XNode::kTextAttribute) == nullptr &&
            ExpatByteCount(parser_) != 0) {
          fr.node->AppendAttr(XNode::kTextAttribute);
        }
      }

      if (fr.owned) {
        std::unique_ptr<XNode> record(fr.node);
        fr.node = nullptr;
        fr.owned = false;
        frames_.pop_back();
        if (!(*callback_)(*record)) {
          stopped_ = true;
          XML_StopParser(parser_, XML_FALSE);
        }
        return;
      }
      frames_.pop_back();
    } catch (...) {
      Fail("exception while finishing an element");
    }
  }

  void Text(const XML_Char* s, int len) {
    if (Aborted() || frames_.empty()) {
      return;
    }
    Frame& fr = frames_.back();
    if (fr.node == nullptr || !fr.need_text) {
      return;
    }
    try {
      if (fr.text.empty()) {  // drop leading whitespace
        while (len > 0 && IsSpace(*s)) {
          ++s;
          --len;
        }
      }
      if (len > 0) {
        fr.text.append(s, static_cast<size_t>(len));
      }
    } catch (...) {
      Fail("out of memory while reading text");
    }
  }

  XNode* root_;
  int stream_depth_;
  const XmlFileUtil::NodeCallback* callback_;
  XML_Parser parser_ = nullptr;
  std::vector<Frame> frames_;
  std::string error_;
  bool failed_ = false;
  bool stopped_ = false;
};

// Returns bytes read, 0 at end of input, or -1 on error (with `error` set).
typedef std::function<int(void*, size_t, std::string&)> ReadFn;

std::string DescribeExpatError(XML_Parser p) {
  return ssprintf(
      "%s at line %lu, column %lu", XML_ErrorString(XML_GetErrorCode(p)),
      static_cast<unsigned long>(ExpatLine(p)),
      static_cast<unsigned long>(ExpatColumn(p)));
}

/* The single parse loop. Reads chunks straight into expat's own buffer (no
 * intermediate copy), updates the trailer checker, and feeds expat. `root` is
 * used in whole-document mode; `callback`/`depth` in streaming mode. */
bool ParseSource(
    const ReadFn& read, XNode* root, const XmlFileUtil::NodeCallback* callback,
    int depth, std::string& error_out) {
  XML_Parser parser = XML_ParserCreate(nullptr);
  if (parser == nullptr) {
    error_out = "couldn't create XML parser (out of memory)";
    return false;
  }

  XmlBuilder builder(root, depth, callback);
  builder.Attach(parser);
  TrailerChecker trailer;

  bool ok = true;
  std::string error;
  for (;;) {
    void* buf = XML_GetBuffer(parser, static_cast<int>(kIoChunk));
    if (buf == nullptr) {
      error = "out of memory while reading XML";
      ok = false;
      break;
    }
    std::string read_error;
    const int n = read(buf, kIoChunk, read_error);
    if (n < 0) {
      error = read_error.empty() ? std::string("read error") : read_error;
      ok = false;
      break;
    }
    trailer.Update(buf, static_cast<size_t>(n));

    const bool final_chunk = (n == 0);
    if (XML_ParseBuffer(parser, n, final_chunk) == XML_STATUS_ERROR) {
      if (builder.stopped_by_callback() && !builder.failed()) {
        XML_ParserFree(parser);
        return true;  // callback asked to stop; not an error
      }
      error = builder.failed() && !builder.error().empty()
                  ? builder.error()
                  : DescribeExpatError(parser);
      ok = false;
      break;
    }
    if (final_chunk) {
      break;
    }
  }
  XML_ParserFree(parser);

  if (ok) {
    ok = trailer.Check(error);
  }
  if (!ok) {
    error_out = error;
  }
  return ok;
}

bool LoadFromStream(XNode& xml, RageFileBasic& f, std::string& error) {
  ReadFn read = [&f](void* buf, size_t n, std::string& err) -> int {
    const int r = f.Read(buf, n);
    if (r < 0) {
      err = f.GetError();
    }
    return r;
  };
  if (!ParseSource(read, &xml, nullptr, 0, error)) {
    xml.Clear();
    return false;
  }
  return true;
}

bool LoadFromPath(XNode& xml, const std::string& file, std::string& error) {
  RageFile f;
  if (!f.Open(file, RageFile::READ)) {
    error = ssprintf(
        "Couldn't open %s for reading: %s", file.c_str(), f.GetError().c_str());
    return false;
  }
  return LoadFromStream(xml, f, error);
}

}  // namespace

// ---------------------------------------------------------------------------
// Public API: loading
// ---------------------------------------------------------------------------

bool XmlFileUtil::LoadFromFileShowErrors(XNode& xml, RageFileBasic& f) {
  std::string error;
  if (LoadFromStream(xml, f, error)) {
    return true;
  }
  LuaHelpers::ReportScriptError(
      ssprintf("XML: LoadFromFile failed: %s", error.c_str()),
      "XML_PARSE_ERROR");
  return false;
}

bool XmlFileUtil::LoadFromFileShowErrors(XNode& xml, const std::string& file) {
  std::string error;
  if (LoadFromPath(xml, file, error)) {
    return true;
  }

  // The main file is missing, unreadable, ill-formed or failed its checksum.
  // Fall back to the previous version if SaveToFileAtomic left one.
  const std::string backup = file + ".bak";
  if (FILEMAN->DoesFileExist(backup)) {
    std::string backup_error;
    if (LoadFromPath(xml, backup, backup_error)) {
      LuaHelpers::ReportScriptError(
          ssprintf(
              "XML: %s could not be loaded (%s); recovered from %s",
              file.c_str(), error.c_str(), backup.c_str()),
          "XML_PARSE_ERROR");
      return true;
    }
  }

  LuaHelpers::ReportScriptError(
      ssprintf(
          "XML: LoadFromFile failed for file: %s: %s", file.c_str(),
          error.c_str()),
      "XML_PARSE_ERROR");
  return false;
}

void XmlFileUtil::Load(
    XNode* node, const std::string& xml, std::string& error_out) {
  size_t pos = 0;
  ReadFn read = [&xml, &pos](void* buf, size_t n, std::string&) -> int {
    const size_t k = std::min(n, xml.size() - pos);
    if (k > 0) {
      std::memcpy(buf, xml.data() + pos, k);
    }
    pos += k;
    return static_cast<int>(k);
  };
  std::string error;
  if (!ParseSource(read, node, nullptr, 0, error)) {
    node->Clear();
    error_out = error;
  }
}

bool XmlFileUtil::LoadStreaming(
    RageFileBasic& f, int depth, const NodeCallback& on_node,
    std::string& error_out) {
  ReadFn read = [&f](void* buf, size_t n, std::string& err) -> int {
    const int r = f.Read(buf, n);
    if (r < 0) {
      err = f.GetError();
    }
    return r;
  };
  return ParseSource(read, nullptr, &on_node, depth < 0 ? 0 : depth, error_out);
}

bool XmlFileUtil::LoadStreamingFromFile(
    const std::string& file, int depth, const NodeCallback& on_node,
    std::string& error_out) {
  RageFile f;
  if (!f.Open(file, RageFile::READ)) {
    error_out = ssprintf(
        "Couldn't open %s for reading: %s", file.c_str(), f.GetError().c_str());
    return false;
  }
  return LoadStreaming(f, depth, on_node, error_out);
}

// ---------------------------------------------------------------------------
// Public API: saving
// ---------------------------------------------------------------------------

std::string XmlFileUtil::GetXML(const XNode* node) {
  RageFileObjMem f;
  BufferedWriter w(f);
  int tab_base = 0;
  WriteNode(node, w, true, tab_base);
  w.FlushBuffer();
  return f.GetString();
}

bool XmlFileUtil::SaveToFile(
    const XNode* node, RageFileBasic& f, const std::string& stylesheet,
    bool write_tabs) {
  WriteResult result;
  return WriteDocument(node, f, stylesheet, write_tabs, false, &result);
}

bool XmlFileUtil::SaveToFile(
    const XNode* node, const std::string& file, const std::string& stylesheet,
    bool write_tabs) {
  SaveOptions options;
  options.stylesheet = stylesheet;
  options.write_tabs = write_tabs;
  options.keep_backup = false;  // don't litter .bak files unless asked
  return SaveToFileAtomic(node, file, options);
}

bool XmlFileUtil::SaveToFileAtomic(
    const XNode* node, const std::string& file, const SaveOptions& options) {
  const std::string tmp = file + ".tmp";
  const std::string backup = file + ".bak";

  // 1. Stream the document into the temp file, checking every write.
  WriteResult result;
  {
    RageFile f;
    if (!f.Open(tmp, RageFile::WRITE)) {
      LuaHelpers::ReportScriptErrorFmt(
          "Couldn't open %s for writing: %s", tmp.c_str(),
          f.GetError().c_str());
      return false;
    }
    const bool ok = WriteDocument(
        node, f, options.stylesheet, options.write_tabs, options.checksum,
        &result);
    f.Close();
    if (!ok) {
      LuaHelpers::ReportScriptErrorFmt(
          "Error writing %s: %s", tmp.c_str(), result.error.c_str());
      FILEMAN->Remove(tmp);
      return false;
    }
  }

  // 2. Make sure what reached the disk is what we wrote.
  if (options.verify_after_write) {
    std::string error;
    if (!VerifyWrittenFile(tmp, result, error)) {
      LuaHelpers::ReportScriptErrorFmt(
          "Error saving %s: %s", file.c_str(), error.c_str());
      FILEMAN->Remove(tmp);
      return false;
    }
  }

  // 3. Swap it into place. The old file is only ever removed after the new
  //    one is complete, and is kept as .bak if requested.
  const bool had_original = FILEMAN->DoesFileExist(file);
  bool have_backup = false;
  if (had_original && options.keep_backup) {
    FILEMAN->Remove(backup);
    have_backup = FILEMAN->Move(file, backup);
    if (!have_backup) {
      LuaHelpers::ReportScriptErrorFmt(
          "Couldn't back up %s; saving anyway", file.c_str());
    }
  }

  bool moved = FILEMAN->Move(tmp, file);
  if (!moved && !have_backup && FILEMAN->DoesFileExist(file)) {
    // Some filesystems won't rename over an existing file.
    FILEMAN->Remove(file);
    moved = FILEMAN->Move(tmp, file);
  }
  if (!moved) {
    if (have_backup) {
      FILEMAN->Move(backup, file);  // put the old version back
      FILEMAN->Remove(tmp);
    }
    // Otherwise leave the complete temp file in place so the data isn't lost.
    LuaHelpers::ReportScriptErrorFmt(
        "Couldn't move %s to %s; the new data is still in %s", tmp.c_str(),
        file.c_str(), tmp.c_str());
    return false;
  }
  return true;
}

#include "LuaReference.h"
class XNodeLuaValue : public XNodeValue {
 public:
  LuaReference value_;
  XNodeValue* Copy() const { return new XNodeLuaValue(*this); }

  template <typename T>
  T GetValue() const {
    T val;
    GetValue(val);
    return val;
  }

  void GetValue(std::string& out) const;
  void GetValue(int& out) const;
  void GetValue(float& out) const;
  void GetValue(bool& out) const;
  void GetValue(unsigned& out) const;
  void PushValue(lua_State* L) const;

  void SetValue(const std::string& v);
  void SetValue(int v);
  void SetValue(float v);
  void SetValue(unsigned v);
  void SetValueFromStack(lua_State* L);
};

void XNodeLuaValue::PushValue(lua_State* L) const { value_.PushSelf(L); }

void XNodeLuaValue::GetValue(std::string& out) const {
  Lua* L = LUA->Get();
  PushValue(L);
  LuaHelpers::Pop(L, out);
  LUA->Release(L);
}
void XNodeLuaValue::GetValue(int& out) const {
  Lua* L = LUA->Get();
  PushValue(L);
  LuaHelpers::Pop(L, out);
  LUA->Release(L);
}
void XNodeLuaValue::GetValue(float& out) const {
  Lua* L = LUA->Get();
  PushValue(L);
  LuaHelpers::Pop(L, out);
  LUA->Release(L);
}
void XNodeLuaValue::GetValue(bool& out) const {
  Lua* L = LUA->Get();
  PushValue(L);
  LuaHelpers::Pop(L, out);
  LUA->Release(L);
}
void XNodeLuaValue::GetValue(unsigned& out) const {
  Lua* L = LUA->Get();
  PushValue(L);
  float val;
  LuaHelpers::Pop(L, val);
  out = unsigned(val);
  LUA->Release(L);
}

void XNodeLuaValue::SetValueFromStack(lua_State* L) { value_.SetFromStack(L); }

void XNodeLuaValue::SetValue(const std::string& v) {
  Lua* L = LUA->Get();
  LuaHelpers::Push(L, v);
  SetValueFromStack(L);
  LUA->Release(L);
}
void XNodeLuaValue::SetValue(int v) {
  Lua* L = LUA->Get();
  LuaHelpers::Push(L, v);
  SetValueFromStack(L);
  LUA->Release(L);
}
void XNodeLuaValue::SetValue(float v) {
  Lua* L = LUA->Get();
  LuaHelpers::Push(L, v);
  SetValueFromStack(L);
  LUA->Release(L);
}
void XNodeLuaValue::SetValue(unsigned v) {
  Lua* L = LUA->Get();
  LuaHelpers::Push(L, (float)v);
  SetValueFromStack(L);
  LUA->Release(L);
}

namespace {
XNodeValue* CompileXMLNodeValue(
    Lua* L, const std::string& name, const XNodeValue* value,
    const std::string& file) {
  std::string expression;
  value->GetValue(expression);

  if (EndsWith(name, "Command")) {
    // Use legacy parsing
    LuaHelpers::ParseCommandList(L, expression, file, true);
  } else if (expression.size() > 0 && expression[0] == '@') {
    // Lua expression
    expression.erase(0, 1);
    LuaHelpers::RunExpression(L, expression, file);
  } else {
    // This is a raw string.
    LuaHelpers::Push(L, expression);
  }

  XNodeLuaValue* ret = new XNodeLuaValue;
  ret->SetValueFromStack(L);
  return ret;
}
}  // namespace

void XmlFileUtil::AnnotateXNodeTree(XNode* node, const std::string& file) {
  std::string dir = Dirname(file);

  std::vector<XNode*> queue;
  queue.push_back(node);
  while (!queue.empty()) {
    node = queue.back();
    queue.pop_back();
    FOREACH_Child(node, child) queue.push_back(child);

    /* Source file, for error messages: */
    node->AppendAttr("_Source", file);

    /* Directory of caller, for relative paths: */
    node->AppendAttr("_Dir", dir);

    /* Note that this node came from a legacy XML file */
    node->AppendAttr("_LegacyXml", true);
  }
}

void XmlFileUtil::CompileXNodeTree(XNode* node, const std::string& file) {
  std::vector<XNode*> to_compile;
  to_compile.push_back(node);

  Lua* L = LUA->Get();
  while (to_compile.size()) {
    node = to_compile.back();
    to_compile.pop_back();
    FOREACH_Child(node, child) to_compile.push_back(child);

    FOREACH_Attr(node, attr) {
      XNodeValue* value =
          CompileXMLNodeValue(L, attr->first, attr->second, file);
      delete attr->second;
      attr->second = value;
    }
  }

  LUA->Release(L);
}

namespace {
XNode* XNodeFromTableRecursive(
    lua_State* L, const std::string& s_name, LuaReference& processed_tables) {
  XNode* node = new XNode(s_name);

  // Set the value of the node to the table.
  {
    XNodeLuaValue* value = new XNodeLuaValue;
    lua_pushvalue(L, -1);
    value->SetValueFromStack(L);
    node->AppendAttrFrom(XNode::kTextAttribute, value);
  }

  // Iterate over the table, pulling out attributes and tables to process.
  std::vector<std::string> node_names_to_add;
  std::vector<LuaReference> nodes_to_add;

  /* Add array elements first, in array order, so iterating over the XNode
   * keeps the array in order. */
  FOREACH_LUATABLEI(L, -1, i) {
    if (!lua_istable(L, -1)) {
      continue;
    }
    node_names_to_add.push_back(ssprintf("%i", i));
    nodes_to_add.push_back(LuaReference());
    nodes_to_add.back().SetFromStack(L);
  }

  int len = node_names_to_add.size();
  FOREACH_LUATABLE(L, -1) {
    // If this entry is a table, add it recursively.
    if (lua_istable(L, -2)) {
      if (lua_isnumber(L, -1)) {
        /* If this number is an integer, and between [1,iLen], then
         * we added this one already above. */
        lua_Number f = lua_tonumber(L, -1);
        int i;
        lua_number2int(i, f);
        if (i >= 1 && i <= len && float(i) == f) {
          continue;
        }
      }

      std::string n_name;
      LuaHelpers::Pop(L, n_name);
      node_names_to_add.push_back(n_name);
      nodes_to_add.push_back(LuaReference());
      nodes_to_add.back().SetFromStack(L);
      continue;
    }

    std::string n_name;
    LuaHelpers::Pop(L, n_name);

    // Otherwise, add an attribute.
    XNodeLuaValue* value = new XNodeLuaValue;
    value->SetValueFromStack(L);
    node->AppendAttrFrom(n_name, value);
  }
  lua_pop(L, 1);

  // Recursively process tables.
  for (size_t i = 0; i < nodes_to_add.size(); ++i) {
    const std::string& node_name = node_names_to_add[i];
    LuaReference& node_to_add = nodes_to_add[i];

    // Check if the table is on the stack.
    processed_tables.PushSelf(L);
    node_to_add.PushSelf(L);  // push table
    lua_gettable(L, -2);

    bool saw_this_table_already = !lua_isnil(L, -1);
    lua_pop(L, 2);  // pop lua_gettable result, ProcessedTables
    if (saw_this_table_already) {
      continue;
    }

    // Add the table to the stack.
    processed_tables.PushSelf(L);
    node_to_add.PushSelf(L);
    lua_pushboolean(L, true);
    lua_settable(L, -3);
    lua_pop(L, 1);  // pop ProcessedTables

    node_to_add.PushSelf(L);
    XNode* new_node = XNodeFromTableRecursive(L, node_name, processed_tables);
    if (new_node) {
      node->AppendChild(new_node);
    }

    // Remove the table from the stack.
    processed_tables.PushSelf(L);
    node_to_add.PushSelf(L);
    lua_pushnil(L);
    lua_settable(L, -3);
    lua_pop(L, 1);  // pop ProcessedTables
  }

  return node;
}

}  // namespace

/* Pop a table off of the stack, and return an XNode tree referring recursively
 * to entries in the table.
 *
 * The table may not contain table cycles; if a cycle is detected, only the
 * first table seen will have a corresponding XNode.
 *
 * Users of the resulting XNode may access the original table via PushValue. */
XNode* XmlFileUtil::XNodeFromTable(lua_State* L) {
  /* Maintain a set of references that we've created. Tables may loop; XNode
   * trees may not. If we encounter a cycle, skip creating an XNode for
   * that node. */
  LuaReference processed_tables;
  lua_newtable(L);
  processed_tables.SetFromStack(L);

  return XNodeFromTableRecursive(L, "Layer", processed_tables);
}

/* Move nodes from pFrom into pTo which don't already exist in pTo. For
 * efficiency, nodes will be moved, not copied, so pFrom will be modified.
 * On return, the contents of pFrom will be undefined and should be deleted. */
void XmlFileUtil::MergeIniUnder(XNode* from, XNode* to) {
  /* Batch up nodes to move, and do them all at once, to deal sanely
   * with the possibility of duplicate child names. */
  std::vector<XNodes::iterator> to_move;

  // Iterate over each section in pFrom.
  XNodes::iterator it = from->GetChildrenBegin();
  while (it != from->GetChildrenEnd()) {
    XNodes::iterator next = it;
    ++next;

    // If this node doesn't exist in pTo, just move the whole node.
    XNode* section_node = *it;
    XNode* child_node = to->GetChild(section_node->GetName());
    if (child_node == nullptr) {
      to_move.push_back(it);
    } else {
      FOREACH_Attr(section_node, it2) {
        // Don't overwrite existing nodes.
        child_node->AppendAttrFrom(it2->first, it2->second->Copy(), false);
      }
    }

    it = next;
  }

  /* Iterate in reverse, since erasing iterators will invalidate the
   * iterators after it. */
  for (int i = to_move.size() - 1; i >= 0; --i) {
    XNode* node = *to_move[i];
    from->RemoveChild(node, false);
    to->AppendChild(node);
  }
}

/*
 * (c) 2001-2006 Chris Danford, Glenn Maynard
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
