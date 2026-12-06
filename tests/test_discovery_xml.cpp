// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// Tests for the XML subset (frontend/agent/discovery_xml.h). The suite pins the three launcher manifests the agent
// reads as a tree, the reference forms (predefined, numeric, CDATA) and, above all, the refusal of a DOCTYPE: that is
// the security property of this unit, because an external entity in a launcher manifest is an XXE. The remaining cases
// pin the two caps and the shapes that must not parse at all.

#include <gtest/gtest.h>

#include <cstddef>
#include <string>
#include <string_view>

#include "frontend/agent/discovery_xml.h"
#include "manifest_fixture.h"

namespace agent = ce::frontend::agent;

namespace {

std::string Load(const std::string& name) {
    std::string bytes = ce::test_manifest::LoadFixture(name);
    EXPECT_FALSE(bytes.empty()) << "missing fixture " << ce::test_manifest::FixturePath(name);
    return bytes;
}

// `depth` nested `<n>` elements.
std::string NestedElements(size_t depth) {
    std::string text;
    for (size_t index = 0; index < depth; ++index) {
        text += "<n>";
    }
    for (size_t index = 0; index < depth; ++index) {
        text += "</n>";
    }
    return text;
}

agent::XmlDiscovery Parse(const std::string& document) {
    return agent::DiscoverXml(document);
}

// `count` empty attributes with distinct names, so only a cap can refuse them: unique names keep the duplicate check
// from firing first.
std::string Attributes(size_t count) {
    std::string text;
    for (size_t index = 0; index < count; ++index) {
        text += " a" + std::to_string(index) + "=\"\"";
    }
    return text;
}

// One root with `count` empty children, each carrying the per-element attribute cap.
std::string ChildrenWithCappedAttributes(size_t count) {
    std::string text = "<a>";
    for (size_t index = 0; index < count; ++index) {
        text += "<b" + Attributes(agent::kMaxXmlAttributesPerElement) + "/>";
    }
    text += "</a>";
    return text;
}

// A document that must be refused, with the status the refusal has to carry.
void ExpectRefused(const std::string& document, agent::ManifestStatus expected) {
    const agent::XmlDiscovery xml = agent::DiscoverXml(document);
    EXPECT_FALSE(xml.ok()) << "document: " << document;
    EXPECT_STREQ(agent::ManifestStatusName(xml.outcome.status), agent::ManifestStatusName(expected))
        << "document: " << document;
    EXPECT_LE(xml.outcome.offset, document.size()) << "document: " << document;
    EXPECT_TRUE(xml.root.name.empty()) << "document: " << document;
}

TEST(DiscoveryXml, ReadsAnAppxManifest) {
    const std::string bytes = Load("appxmanifest.xml");
    const agent::XmlDiscovery xml = agent::DiscoverXml(bytes);
    ASSERT_TRUE(xml.ok()) << agent::ManifestStatusName(xml.outcome.status) << " at " << xml.outcome.offset;

    // Names are kept as written: no namespace is expanded or stripped, so the caller matches the document's spelling.
    EXPECT_EQ(xml.root.name, "Package");
    const std::string* schema = xml.root.Attribute("xmlns");
    ASSERT_NE(schema, nullptr);
    EXPECT_EQ(*schema, "http://schemas.microsoft.com/appx/manifest/foundation/windows10");

    const agent::XmlNode* identity = xml.root.Child("Identity");
    ASSERT_NE(identity, nullptr);
    const std::string* name = identity->Attribute("Name");
    ASSERT_NE(name, nullptr);
    EXPECT_EQ(*name, "Microsoft.SolitairCollection");
    const std::string* architecture = identity->Attribute("ProcessorArchitecture");
    ASSERT_NE(architecture, nullptr);
    EXPECT_EQ(*architecture, "x64");

    const agent::XmlNode* applications = xml.root.Child("Applications");
    ASSERT_NE(applications, nullptr);
    const agent::XmlNode* application = applications->Child("Application");
    ASSERT_NE(application, nullptr);
    const std::string* executable = application->Attribute("Executable");
    ASSERT_NE(executable, nullptr);
    EXPECT_EQ(*executable, "Solitair.exe");
    // The prefixed element is a different name from the unprefixed one and is found by the spelling it has here.
    const agent::XmlNode* visual = application->Child("uap:VisualElements");
    ASSERT_NE(visual, nullptr);
    const std::string* description = visual->Attribute("Description");
    ASSERT_NE(description, nullptr);
    EXPECT_EQ(*description, "Play Solitair & Spider");
    EXPECT_EQ(application->Child("Missing"), nullptr);
    EXPECT_EQ(application->Attribute("Missing"), nullptr);
}

TEST(DiscoveryXml, ReadsAMicrosoftGameConfig) {
    const std::string bytes = Load("microsoftgame.config");
    const agent::XmlDiscovery xml = agent::DiscoverXml(bytes);
    ASSERT_TRUE(xml.ok()) << agent::ManifestStatusName(xml.outcome.status) << " at " << xml.outcome.offset;
    EXPECT_EQ(xml.root.name, "Game");

    // The attributes that matter sit on a continuation line in this file, so this pins that a line break is ordinary
    // whitespace between attributes.
    const agent::XmlNode* visuals = xml.root.Child("ShellVisuals");
    ASSERT_NE(visuals, nullptr);
    const std::string* display_name = visuals->Attribute("DefaultDisplayName");
    ASSERT_NE(display_name, nullptr);
    EXPECT_EQ(*display_name, "Forza Motorsport");
    const std::string* logo = visuals->Attribute("Square44x44Logo");
    ASSERT_NE(logo, nullptr);
    EXPECT_EQ(*logo, "SmallLogo.png");

    const agent::XmlNode* executables = xml.root.Child("ExecutableList");
    ASSERT_NE(executables, nullptr);
    ASSERT_EQ(executables->children.size(), 2u);
    const std::string* second = executables->children[1].Attribute("Name");
    ASSERT_NE(second, nullptr);
    EXPECT_EQ(*second, "ForzaMotorsportBenchmark.exe");

    const agent::XmlNode* store_id = xml.root.Child("StoreId");
    ASSERT_NE(store_id, nullptr);
    EXPECT_EQ(store_id->text, "9N0K5X0Q6B1T");
}

TEST(DiscoveryXml, ReadsAnEaInstallerDataManifest) {
    const std::string bytes = Load("ea_installerdata.xml");
    const agent::XmlDiscovery xml = agent::DiscoverXml(bytes);
    ASSERT_TRUE(xml.ok()) << agent::ManifestStatusName(xml.outcome.status) << " at " << xml.outcome.offset;
    EXPECT_EQ(xml.root.name, "DiPManifest");
    const std::string* version = xml.root.Attribute("version");
    ASSERT_NE(version, nullptr);
    EXPECT_EQ(*version, "3");

    const agent::XmlNode* game = xml.root.Child("game");
    ASSERT_NE(game, nullptr);
    const agent::XmlNode* name = game->Child("name");
    ASSERT_NE(name, nullptr);
    // A numeric character reference, decoded to the UTF-8 the agent hands on.
    EXPECT_EQ(name->text, "Mass Effect\xE2\x84\xA2" " Legendary Edition");

    const agent::XmlNode* directory = game->Child("installDirectory");
    ASSERT_NE(directory, nullptr);
    EXPECT_EQ(directory->text, "D:\\Games\\Mass Effect Legendary Edition\\");

    // Inside CDATA an ampersand is data, not a reference, so the text arrives exactly as the file spelled it.
    const agent::XmlNode* description = game->Child("description");
    ASSERT_NE(description, nullptr);
    EXPECT_EQ(description->text, "Space opera &amp; shooting");

    const agent::XmlNode* content_ids = xml.root.Child("contentIDs");
    ASSERT_NE(content_ids, nullptr);
    ASSERT_EQ(content_ids->children.size(), 2u);
    EXPECT_EQ(content_ids->children[0].text, "194908");
    EXPECT_EQ(content_ids->children[1].text, "194909");
}

TEST(DiscoveryXml, RefusesADoctypeWithAnExternalEntity) {
    // The hostile case of this unit and the reason the reader exists at all: the file names an external entity, and a
    // parser that resolved it would read whatever the manifest chose. The refusal is the DOCTYPE, before the entity
    // is ever looked at.
    const std::string bytes = Load("xml_doctype_xxe.xml");
    const agent::XmlDiscovery xml = agent::DiscoverXml(bytes);
    EXPECT_FALSE(xml.ok());
    EXPECT_EQ(xml.outcome.status, agent::ManifestStatus::DoctypeRefused);
    EXPECT_LE(xml.outcome.offset, bytes.size());
    EXPECT_TRUE(xml.root.name.empty());
    EXPECT_TRUE(xml.root.children.empty());
}

TEST(DiscoveryXml, RefusesADoctypeInEverySpellingAndPosition) {
    ExpectRefused("<!DOCTYPE Package><Package/>", agent::ManifestStatus::DoctypeRefused);
    ExpectRefused("<?xml version=\"1.0\"?><!doctype package><Package/>", agent::ManifestStatus::DoctypeRefused);
    ExpectRefused("<Package><!DOCTYPE Package></Package>", agent::ManifestStatus::DoctypeRefused);
    // Any other markup declaration is refused as well: only a DTD could define one, and this reader has no DTD.
    ExpectRefused("<!ELEMENT Package ANY><Package/>", agent::ManifestStatus::Malformed);
}

TEST(DiscoveryXml, RefusesAnElementThatDoesNotClose) {
    const std::string bytes = Load("xml_unclosed_element.xml");
    const agent::XmlDiscovery xml = agent::DiscoverXml(bytes);
    EXPECT_EQ(xml.outcome.status, agent::ManifestStatus::Malformed);
    EXPECT_LE(xml.outcome.offset, bytes.size());
    ExpectRefused("<Package>", agent::ManifestStatus::Malformed);
    ExpectRefused("<Package><Identity></Package>", agent::ManifestStatus::Malformed);
}

TEST(DiscoveryXml, RefusesReferencesItCannotResolve) {
    // Without a DTD only the five predefined entities and numeric references exist, so a named one is refused instead
    // of silently becoming nothing.
    ExpectRefused("<a>&nbsp;</a>", agent::ManifestStatus::Malformed);
    ExpectRefused("<a>&#0;</a>", agent::ManifestStatus::Malformed);
    ExpectRefused("<a>&#xD800;</a>", agent::ManifestStatus::Malformed);
    ExpectRefused("<a>&#x110000;</a>", agent::ManifestStatus::Malformed);
    ExpectRefused("<a>&amp</a>", agent::ManifestStatus::Malformed);
    // The forms that do resolve.
    const agent::XmlDiscovery xml = Parse("<a>&lt;&gt;&amp;&quot;&apos;&#65;&#x42;</a>");
    ASSERT_TRUE(xml.ok()) << agent::ManifestStatusName(xml.outcome.status);
    EXPECT_EQ(xml.root.text, "<>&\"'AB");
}

TEST(DiscoveryXml, RefusesAmbiguousAndIllFormedMarkup) {
    ExpectRefused("<a b=\"1\" b=\"2\"/>", agent::ManifestStatus::Malformed);  // two values for one name
    ExpectRefused("<a b=1/>", agent::ManifestStatus::Malformed);              // an unquoted value
    ExpectRefused("<a/><b/>", agent::ManifestStatus::Malformed);              // a second root
    ExpectRefused("<a/>trailing", agent::ManifestStatus::Malformed);
    ExpectRefused("<a b=\"1\"c=\"2\"/>", agent::ManifestStatus::Malformed);   // no space before the attribute
    ExpectRefused("text before the root<a/>", agent::ManifestStatus::Malformed);
    ExpectRefused("<a><![CDATA[unterminated</a>", agent::ManifestStatus::Malformed);
    ExpectRefused("<a><!-- unterminated", agent::ManifestStatus::Malformed);
}

TEST(DiscoveryXml, AcceptsSixteenNestedElementsAndRefusesSeventeen) {
    const agent::XmlDiscovery at_cap = Parse(NestedElements(agent::kMaxManifestDepth));
    ASSERT_TRUE(at_cap.ok()) << agent::ManifestStatusName(at_cap.outcome.status)
                             << " at " << at_cap.outcome.offset;
    const agent::XmlDiscovery over_cap = Parse(NestedElements(agent::kMaxManifestDepth + 1));
    EXPECT_EQ(over_cap.outcome.status, agent::ManifestStatus::LimitExceeded);
    EXPECT_LE(over_cap.outcome.offset, NestedElements(agent::kMaxManifestDepth + 1).size());
}

TEST(DiscoveryXml, CapsTheElementCount) {
    std::string document = "<a>";
    for (size_t index = 0; index < agent::kMaxManifestEntries; ++index) {
        document += "<b/>";
    }
    document += "</a>";
    // The root plus kMaxManifestEntries children is one more element than the cap allows.
    EXPECT_EQ(agent::DiscoverXml(document).outcome.status, agent::ManifestStatus::LimitExceeded);
}

TEST(DiscoveryXml, CapsTheAttributesOnOneElement) {
    // Both sides of the per-element cap. It is here because the duplicate check scans the attributes the element
    // already holds: without the cap one element could hold the whole entry budget and that scan would be quadratic in
    // it, inside a walk of directories the user can write to.
    const agent::XmlDiscovery at_cap = Parse("<a" + Attributes(agent::kMaxXmlAttributesPerElement) + "/>");
    ASSERT_TRUE(at_cap.ok()) << agent::ManifestStatusName(at_cap.outcome.status) << " at " << at_cap.outcome.offset;
    EXPECT_EQ(at_cap.root.attributes.size(), agent::kMaxXmlAttributesPerElement);
    const agent::XmlDiscovery over_cap = Parse("<a" + Attributes(agent::kMaxXmlAttributesPerElement + 1) + "/>");
    EXPECT_EQ(over_cap.outcome.status, agent::ManifestStatus::LimitExceeded);
}

TEST(DiscoveryXml, CountsAttributesAgainstTheSharedEntryBudget) {
    // An attribute is a node of the tree, so it spends an entry: a document of tiny elements cannot grow the tree
    // through attributes. The last count that fits and the first that does not are one element apart.
    const size_t fitting = (agent::kMaxManifestEntries - 1) / (agent::kMaxXmlAttributesPerElement + 1);
    const agent::XmlDiscovery under = agent::DiscoverXml(ChildrenWithCappedAttributes(fitting));
    ASSERT_TRUE(under.ok()) << agent::ManifestStatusName(under.outcome.status) << " at " << under.outcome.offset;
    EXPECT_EQ(agent::DiscoverXml(ChildrenWithCappedAttributes(fitting + 1)).outcome.status,
              agent::ManifestStatus::LimitExceeded);
}

TEST(DiscoveryXml, CapsCharacterDataAtTheStringLimit) {
    const std::string at_cap = "<a>" + std::string(agent::kMaxManifestStringBytes, 'x') + "</a>";
    ASSERT_TRUE(agent::DiscoverXml(at_cap).ok());
    const std::string over_cap = "<a>" + std::string(agent::kMaxManifestStringBytes + 1, 'x') + "</a>";
    EXPECT_EQ(agent::DiscoverXml(over_cap).outcome.status, agent::ManifestStatus::LimitExceeded);
}

TEST(DiscoveryXml, ReadsCommentsAndEmptyElementsInsideContent) {
    const agent::XmlDiscovery xml = Parse("<a>one<!-- a comment with < and & in it -->two<?pi data?><b/>three</a>");
    ASSERT_TRUE(xml.ok()) << agent::ManifestStatusName(xml.outcome.status) << " at " << xml.outcome.offset;
    EXPECT_EQ(xml.root.text, "onetwothree");
    ASSERT_EQ(xml.root.children.size(), 1u);
    EXPECT_EQ(xml.root.children[0].name, "b");
}

TEST(DiscoveryXml, RefusesEmptyOversizedAndNonUtf8Input) {
    EXPECT_EQ(agent::DiscoverXml(std::string_view{}).outcome.status, agent::ManifestStatus::EmptyInput);
    const std::string oversized("<a/>" + std::string(agent::kMaxManifestBytes, ' '));
    EXPECT_EQ(agent::DiscoverXml(oversized).outcome.status, agent::ManifestStatus::TooLarge);
    // A manifest in a legacy code page is refused rather than converted, because the agent passes UTF-8 on.
    const std::string invalid_utf8 = std::string("<a name=\"Gr") + std::string(1, static_cast<char>(0xFC)) + "n\"/>";
    EXPECT_EQ(agent::DiscoverXml(invalid_utf8).outcome.status, agent::ManifestStatus::NotUtf8);
    // Whitespace alone is not a document: there is no root element.
    EXPECT_EQ(agent::DiscoverXml(" \n\t ").outcome.status, agent::ManifestStatus::Malformed);
}

}  // namespace
