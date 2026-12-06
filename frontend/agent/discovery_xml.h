// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The XML subset the launcher manifests need (discovery_manifest.h holds the shared caps and the reason these parsers
// take bytes).
//
// Three manifests in this tree's scope are XML: EA's `installerdata.xml`, `MicrosoftGame.config` and
// `AppxManifest.xml`. All three use elements, attributes, the five predefined entities and CDATA, and none of them
// needs a document type definition. That is exactly the subset this reader accepts, and the omission is the security
// property of the unit: a DOCTYPE can declare an external entity, and a parser that resolves one on a manifest inside
// a user-writable directory reads an arbitrary file for whoever wrote the manifest (an XXE). So a DOCTYPE is refused
// outright with its own status, any other markup declaration is refused as malformed, only the five predefined
// entities and numeric character references are resolved, and no byte outside the caller's buffer is ever consulted.
//
// Names are kept exactly as written, namespace prefix included, so a caller can match `Application` or
// `uap:VisualElements` as the document spelled it. `text` is the character data directly inside an element in
// document order, entity-decoded and not trimmed: a launcher manifest is not pretty-printed consistently enough for a
// reader to decide which whitespace a caller meant.

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "frontend/agent/discovery_manifest.h"

namespace ce::frontend::agent {

// Attributes on one element. A launcher manifest carries fewer than twenty (the widest tag in this tree's fixtures has
// four), so this leaves room and still bounds what the duplicate check costs: the reader refuses a repeated name by
// comparing the new one against the attributes the element already holds, and this keeps that scan at the square of a
// small constant per element instead of the square of the whole document's entry budget.
inline constexpr size_t kMaxXmlAttributesPerElement = 64;

// One attribute, in document order. A duplicate name is refused rather than resolved, so an `Attribute` lookup can
// never return one of two values.
struct XmlAttribute {
    std::string name;
    std::string value;
};

struct XmlNode {
    std::string name;
    std::vector<XmlAttribute> attributes;
    std::string text;
    std::vector<XmlNode> children;

    // The first child with that name, or NULL. Both lookups are case-sensitive, because XML is.
    const XmlNode* Child(std::string_view name) const;
    // The value of that attribute, or NULL.
    const std::string* Attribute(std::string_view name) const;
};

struct XmlDiscovery {
    ManifestOutcome outcome;
    XmlNode root;

    bool ok() const { return outcome.ok(); }
};

// Parses one document. The outcome is a refusal for a DOCTYPE, for a document that does not hold together, and for
// one that is not XML at all; `root` is only filled in when the outcome is Ok.
XmlDiscovery DiscoverXml(std::string_view bytes);

}  // namespace ce::frontend::agent
