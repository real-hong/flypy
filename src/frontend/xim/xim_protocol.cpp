#include "frontend/xim/xim_protocol.hpp"
#include "core/platform_nosudo.hpp"

#include <array>
#include <cstring>

namespace flypy::xim {

void XimWriter::put_u8(std::uint8_t v) {
    buf_.push_back(v);
}

void XimWriter::put_u16(std::uint16_t v) {
    std::uint8_t b[2]{};
    if (big_endian_) write_be<std::uint16_t>(b, v);
    else write_le<std::uint16_t>(b, v);
    buf_.insert(buf_.end(), b, b + 2);
}

void XimWriter::put_u32(std::uint32_t v) {
    std::uint8_t b[4]{};
    if (big_endian_) write_be<std::uint32_t>(b, v);
    else write_le<std::uint32_t>(b, v);
    buf_.insert(buf_.end(), b, b + 4);
}

void XimWriter::put_bytes(std::span<const std::uint8_t> b) {
    buf_.insert(buf_.end(), b.begin(), b.end());
}

void XimWriter::put_zeros(std::size_t count) {
    buf_.insert(buf_.end(), count, 0);
}

void XimWriter::pad_to_4() {
    const std::size_t pad = xim_pad4(buf_.size());
    if (pad > 0) put_zeros(pad);
}

void XimWriter::put_xim_string16(std::string_view s) {
    put_u16(static_cast<std::uint16_t>(s.size()));
    buf_.insert(buf_.end(),
                reinterpret_cast<const std::uint8_t*>(s.data()),
                reinterpret_cast<const std::uint8_t*>(s.data()) + s.size());
    put_zeros(xim_pad4(2 + s.size()));
}

std::vector<std::uint8_t> XimWriter::finalize_packet(std::uint8_t major_op, std::uint8_t minor_op) const {
    const std::size_t body_pad = xim_pad4(buf_.size());
    const std::size_t body_total = buf_.size() + body_pad;
    const auto words = static_cast<std::uint16_t>(body_total / 4);

    std::vector<std::uint8_t> pkt(4 + body_total, 0);
    pkt[0] = major_op;
    pkt[1] = minor_op;
    if (big_endian_) write_be<std::uint16_t>(pkt.data() + 2, words);
    else write_le<std::uint16_t>(pkt.data() + 2, words);

    if (!buf_.empty()) {
        std::memcpy(pkt.data() + 4, buf_.data(), buf_.size());
    }
    return pkt;
}

bool XimReader::get_u8(std::uint8_t& out) noexcept {
    if (pos_ + 1 > data_.size()) return false;
    out = data_[pos_++];
    return true;
}

bool XimReader::get_u16(std::uint16_t& out) noexcept {
    if (pos_ + 2 > data_.size()) return false;
    out = big_endian_ ? read_be<std::uint16_t>(data_.data() + pos_)
                      : read_le<std::uint16_t>(data_.data() + pos_);
    pos_ += 2;
    return true;
}

bool XimReader::get_i16(std::int16_t& out) noexcept {
    std::uint16_t u = 0;
    if (!get_u16(u)) return false;
    out = static_cast<std::int16_t>(u);
    return true;
}

bool XimReader::get_u32(std::uint32_t& out) noexcept {
    if (pos_ + 4 > data_.size()) return false;
    out = big_endian_ ? read_be<std::uint32_t>(data_.data() + pos_)
                      : read_le<std::uint32_t>(data_.data() + pos_);
    pos_ += 4;
    return true;
}

bool XimReader::get_span(std::size_t len, std::span<const std::uint8_t>& out) noexcept {
    if (pos_ + len > data_.size()) return false;
    out = data_.subspan(pos_, len);
    pos_ += len;
    return true;
}

bool XimReader::skip(std::size_t len) noexcept {
    if (pos_ + len > data_.size()) return false;
    pos_ += len;
    return true;
}

std::vector<std::uint8_t> encode_compound_text_utf8(std::string_view utf8_str) {
    bool has_non_ascii = false;
    for (char c : utf8_str) {
        if (static_cast<std::uint8_t>(c) >= 0x80u) {
            has_non_ascii = true;
            break;
        }
    }

    std::vector<std::uint8_t> out;
    if (!has_non_ascii) {
        out.assign(reinterpret_cast<const std::uint8_t*>(utf8_str.data()),
                   reinterpret_cast<const std::uint8_t*>(utf8_str.data()) + utf8_str.size());
        return out;
    }

    // ISO-2022 Compound Text UTF-8 designation: ESC % G <UTF-8 bytes> ESC % @
    out.reserve(utf8_str.size() + 6);
    out.push_back(0x1Bu);
    out.push_back(0x25u); // '%'
    out.push_back(0x47u); // 'G'
    out.insert(out.end(),
               reinterpret_cast<const std::uint8_t*>(utf8_str.data()),
               reinterpret_cast<const std::uint8_t*>(utf8_str.data()) + utf8_str.size());
    out.push_back(0x1Bu);
    out.push_back(0x25u); // '%'
    out.push_back(0x40u); // '@'
    return out;
}

std::vector<std::uint8_t> build_xim_open_reply_packet(std::uint16_t imid, bool big_endian) {
    struct AttrDef {
        std::uint16_t id;
        std::uint16_t type;
        std::string_view name;
    };

    constexpr std::array<AttrDef, 1> kImAttrs = {{
        {kImAttrQueryInputStyle, kXimTypeStyles, "queryInputStyle"},
    }};

    // Note: "separatorofNestedList" MUST have lowercase 'o' in "of" per <X11/Xlib.h> XNSeparatorofNestedList!
    constexpr std::array<AttrDef, 20> kIcAttrs = {{
        {kIcAttrSeparator, kXimTypeSeparator, "separatorofNestedList"},
        {kIcAttrInputStyle, kXimTypeCard32, "inputStyle"},
        {kIcAttrClientWindow, kXimTypeWindow, "clientWindow"},
        {kIcAttrFocusWindow, kXimTypeWindow, "focusWindow"},
        {kIcAttrFilterEvents, kXimTypeCard32, "filterEvents"},
        {kIcAttrPreeditAttributes, kXimTypeNest, "preeditAttributes"},
        {kIcAttrStatusAttributes, kXimTypeNest, "statusAttributes"},
        {kIcAttrSpotLocation, kXimTypeXPoint, "spotLocation"},
        {kIcAttrArea, kXimTypeXRectangle, "area"},
        {kIcAttrAreaNeeded, kXimTypeXRectangle, "areaNeeded"},
        {kIcAttrFontSet, kXimTypeXFontSet, "fontSet"},
        {kIcAttrForeground, kXimTypeCard32, "foreground"},
        {kIcAttrBackground, kXimTypeCard32, "background"},
        {kIcAttrBgPixmap, kXimTypeCard32, "backgroundPixmap"},
        {kIcAttrColormap, kXimTypeCard32, "colorMap"},
        {kIcAttrStdColormap, kXimTypeCard32, "stdColorMap"},
        {kIcAttrLineSpace, kXimTypeCard32, "lineSpace"},
        {kIcAttrCursor, kXimTypeCard32, "cursor"},
        {kIcAttrResetState, kXimTypeCard32, "resetState"},
        {kIcAttrPreeditState, kXimTypeCard32, "preeditState"},
    }};

    XimWriter im_list(big_endian);
    for (const auto& a : kImAttrs) {
        im_list.put_u16(a.id);
        im_list.put_u16(a.type);
        im_list.put_xim_string16(a.name);
    }

    XimWriter ic_list(big_endian);
    for (const auto& a : kIcAttrs) {
        ic_list.put_u16(a.id);
        ic_list.put_u16(a.type);
        ic_list.put_xim_string16(a.name);
    }

    XimWriter w(big_endian);
    w.put_u16(imid);
    w.put_u16(static_cast<std::uint16_t>(im_list.body().size()));
    w.put_bytes(im_list.body());
    w.put_u16(static_cast<std::uint16_t>(ic_list.body().size()));
    w.put_u16(0); // 2-byte unused pad before LISTofXICATTR per XIM Appendix B!
    w.put_bytes(ic_list.body());

    return w.finalize_packet(kXimOpenReply, 0);
}

} // namespace flypy::xim
