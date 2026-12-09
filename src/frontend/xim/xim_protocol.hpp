#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace flypy::xim {

// Official X11R6 XIM Major Opcodes (XimProto.h)
inline constexpr std::uint8_t kXimConnect = 1;
inline constexpr std::uint8_t kXimConnectReply = 2;
inline constexpr std::uint8_t kXimDisconnect = 3;
inline constexpr std::uint8_t kXimDisconnectReply = 4;
inline constexpr std::uint8_t kXimError = 20;
inline constexpr std::uint8_t kXimOpen = 30;
inline constexpr std::uint8_t kXimOpenReply = 31;
inline constexpr std::uint8_t kXimClose = 32;
inline constexpr std::uint8_t kXimCloseReply = 33;
inline constexpr std::uint8_t kXimSetEventMask = 37;
inline constexpr std::uint8_t kXimEncodingNegotiation = 38;
inline constexpr std::uint8_t kXimEncodingNegotiationReply = 39;
inline constexpr std::uint8_t kXimQueryExtension = 40;
inline constexpr std::uint8_t kXimQueryExtensionReply = 41;
inline constexpr std::uint8_t kXimSetImValues = 42;
inline constexpr std::uint8_t kXimSetImValuesReply = 43;
inline constexpr std::uint8_t kXimGetImValues = 44;
inline constexpr std::uint8_t kXimGetImValuesReply = 45;
inline constexpr std::uint8_t kXimCreateIc = 50;
inline constexpr std::uint8_t kXimCreateIcReply = 51;
inline constexpr std::uint8_t kXimDestroyIc = 52;
inline constexpr std::uint8_t kXimDestroyIcReply = 53;
inline constexpr std::uint8_t kXimSetIcValues = 54;
inline constexpr std::uint8_t kXimSetIcValuesReply = 55;
inline constexpr std::uint8_t kXimGetIcValues = 56;
inline constexpr std::uint8_t kXimGetIcValuesReply = 57;
inline constexpr std::uint8_t kXimSetIcFocus = 58;
inline constexpr std::uint8_t kXimUnsetIcFocus = 59;
inline constexpr std::uint8_t kXimForwardEvent = 60;
inline constexpr std::uint8_t kXimSync = 61;
inline constexpr std::uint8_t kXimSyncReply = 62;
inline constexpr std::uint8_t kXimCommit = 63;
inline constexpr std::uint8_t kXimResetIc = 64;
inline constexpr std::uint8_t kXimResetIcReply = 65;

// XIM Attribute Value Types (XimProto.h)
inline constexpr std::uint16_t kXimTypeSeparator = 0;
inline constexpr std::uint16_t kXimTypeCard8 = 1;
inline constexpr std::uint16_t kXimTypeCard16 = 2;
inline constexpr std::uint16_t kXimTypeCard32 = 3;
inline constexpr std::uint16_t kXimTypeString8 = 4;
inline constexpr std::uint16_t kXimTypeWindow = 5;
inline constexpr std::uint16_t kXimTypeStyles = 10;
inline constexpr std::uint16_t kXimTypeXRectangle = 11;
inline constexpr std::uint16_t kXimTypeXPoint = 12;
inline constexpr std::uint16_t kXimTypeXFontSet = 13;
inline constexpr std::uint16_t kXimTypeHotKeyTriggers = 15;
inline constexpr std::uint16_t kXimTypeHotKeyState = 16;
inline constexpr std::uint16_t kXimTypeStringConv = 17;
inline constexpr std::uint16_t kXimTypeNest = 0x7FFFu;

// Input Styles (<X11/Xlib.h>)
inline constexpr std::uint32_t kXIMPreeditArea = 0x0001u;
inline constexpr std::uint32_t kXIMPreeditCallbacks = 0x0002u;
inline constexpr std::uint32_t kXIMPreeditPosition = 0x0004u;
inline constexpr std::uint32_t kXIMPreeditNothing = 0x0008u;
inline constexpr std::uint32_t kXIMStatusArea = 0x0100u;
inline constexpr std::uint32_t kXIMStatusCallbacks = 0x0200u;
inline constexpr std::uint32_t kXIMStatusNothing = 0x0400u;

// ForwardEvent & Commit flags
inline constexpr std::uint16_t kXimSynchronous = 0x0001u;
inline constexpr std::uint16_t kXimLookupChars = 0x0002u;

// Server-assigned IM & IC Attribute IDs advertised in XIM_OPEN_REPLY
inline constexpr std::uint16_t kImAttrQueryInputStyle = 0;

enum IcAttrId : std::uint16_t {
    kIcAttrSeparator = 0,          // "separatorofNestedList" (lowercase 'o' per Xlib.h!)
    kIcAttrInputStyle = 1,         // "inputStyle"
    kIcAttrClientWindow = 2,       // "clientWindow"
    kIcAttrFocusWindow = 3,        // "focusWindow"
    kIcAttrFilterEvents = 4,       // "filterEvents"
    kIcAttrPreeditAttributes = 5,  // "preeditAttributes" (XimType_NEST)
    kIcAttrStatusAttributes = 6,   // "statusAttributes" (XimType_NEST)
    kIcAttrSpotLocation = 7,       // "spotLocation" (XPoint)
    kIcAttrArea = 8,               // "area" (XRectangle)
    kIcAttrAreaNeeded = 9,         // "areaNeeded" (XRectangle)
    kIcAttrFontSet = 10,           // "fontSet" (XFontSet)
    kIcAttrForeground = 11,        // "foreground" (CARD32)
    kIcAttrBackground = 12,        // "background" (CARD32)
    kIcAttrBgPixmap = 13,          // "backgroundPixmap" (CARD32)
    kIcAttrColormap = 14,          // "colorMap" (CARD32)
    kIcAttrStdColormap = 15,       // "stdColorMap" (CARD32)
    kIcAttrLineSpace = 16,         // "lineSpace" (CARD32)
    kIcAttrCursor = 17,            // "cursor" (CARD32)
    kIcAttrResetState = 18,        // "resetState" (CARD32)
    kIcAttrPreeditState = 19,      // "preeditState" (CARD32)
};

[[nodiscard]] constexpr std::size_t xim_pad4(std::size_t n) noexcept {
    return (4u - (n & 3u)) & 3u;
}

class XimWriter {
public:
    explicit XimWriter(bool big_endian = false) noexcept : big_endian_(big_endian) {}

    void put_u8(std::uint8_t v);
    void put_u16(std::uint16_t v);
    void put_i16(std::int16_t v) { put_u16(static_cast<std::uint16_t>(v)); }
    void put_u32(std::uint32_t v);
    void put_bytes(std::span<const std::uint8_t> b);
    void put_zeros(std::size_t count);
    void pad_to_4();

    // XIM STRING: uint16 n + bytes[n] + pad4(2 + n)
    void put_xim_string16(std::string_view s);

    // Wraps current body with 4-byte XIM packet header [major_op, minor_op, length_in_words]
    [[nodiscard]] std::vector<std::uint8_t> finalize_packet(std::uint8_t major_op, std::uint8_t minor_op = 0) const;

    [[nodiscard]] const std::vector<std::uint8_t>& body() const noexcept { return buf_; }

private:
    bool big_endian_ = false;
    std::vector<std::uint8_t> buf_;
};

class XimReader {
public:
    XimReader(std::span<const std::uint8_t> data, bool big_endian = false) noexcept
        : data_(data), big_endian_(big_endian) {}

    [[nodiscard]] std::size_t remaining() const noexcept { return data_.size() - pos_; }
    [[nodiscard]] std::size_t position() const noexcept { return pos_; }

    bool get_u8(std::uint8_t& out) noexcept;
    bool get_u16(std::uint16_t& out) noexcept;
    bool get_i16(std::int16_t& out) noexcept;
    bool get_u32(std::uint32_t& out) noexcept;
    bool get_span(std::size_t len, std::span<const std::uint8_t>& out) noexcept;
    bool skip(std::size_t len) noexcept;

private:
    std::span<const std::uint8_t> data_;
    std::size_t pos_ = 0;
    bool big_endian_ = false;
};

// Encodes UTF-8 string into X11 Compound Text (ISO-2022 UTF-8 designation `\x1b%G<UTF-8>\x1b%@`),
// verified 100% lossless against libX11 Xutf8LookupString for both BMP and 4-byte ExtB Hanzi.
[[nodiscard]] std::vector<std::uint8_t> encode_compound_text_utf8(std::string_view utf8_str);

// Builds standard XIM_OPEN_REPLY payload advertising full IM and IC attribute tables
[[nodiscard]] std::vector<std::uint8_t> build_xim_open_reply_packet(std::uint16_t imid, bool big_endian);

} // namespace flypy::xim
