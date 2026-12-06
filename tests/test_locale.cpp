#include <gtest/gtest.h>
#include "i18n.h"
#include "test_helpers.h"
#include <string>
#include <string_view>
#include <utility>

class LocaleTest : public ::testing::Test {
protected:
    ScopedLanguage restore_language_;
};

// 設定のキーでその言語の表を選び、終了時に同じキーを保存するので次回も同じ言語になる。
TEST_F(LocaleTest, ExplicitLanguagePicksItsTableAndKeyRoundTrips)
{
    const std::pair<const wchar_t*, const i18n::Strings*> kCases[] = {
        { L"ja", &i18n::kJa },
        { L"en", &i18n::kEn },
        { L"zh", &i18n::kZh },
        { L"zh-hant", &i18n::kZhHant },
        { L"ko", &i18n::kKo },
    };
    for (const auto& [key, table] : kCases) {
        SCOPED_TRACE(std::wstring(key));
        i18n::Init(key);
        EXPECT_EQ(&i18n::S(), table);
        EXPECT_EQ(i18n::ChosenLanguage(), table);
        EXPECT_EQ(i18n::ConfigLangKey(), key);
    }
}

// 空や知らないキーは OS の表示言語に合わせる。保存は空にし、次回も OS の表示言語で決める (OS の言語を変えたら追従する)。
TEST_F(LocaleTest, FollowingOsSavesEmptyKey)
{
    for (const wchar_t* key : { L"", L"fr" }) {
        SCOPED_TRACE(std::wstring(key));
        i18n::Init(key);
        EXPECT_EQ(&i18n::S(), &i18n::SystemStrings());
        EXPECT_EQ(i18n::ChosenLanguage(), nullptr);
        EXPECT_TRUE(i18n::ConfigLangKey().empty());
    }
}

// 設定ダイアログで選び直すと、表示中の文言と保存する値がすぐ変わる。
TEST_F(LocaleTest, SetLanguageSwitchesImmediately)
{
    i18n::Init(L"ja");
    i18n::SetLanguage(&i18n::kKo);
    EXPECT_EQ(&i18n::S(), &i18n::kKo);
    EXPECT_EQ(i18n::ConfigLangKey(), L"ko");

    i18n::SetLanguage(nullptr);
    EXPECT_EQ(&i18n::S(), &i18n::SystemStrings());
    EXPECT_TRUE(i18n::ConfigLangKey().empty());
}

TEST_F(LocaleTest, UiLanguagePicksStrings)
{
    struct Case {
        LANGID langid;
        const i18n::Strings* expected;
    };
    const Case cases[] = {
        { MAKELANGID(LANG_JAPANESE, SUBLANG_JAPANESE_JAPAN), &i18n::kJa },
        { MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US), &i18n::kEn },
        { MAKELANGID(LANG_FRENCH, SUBLANG_FRENCH), &i18n::kEn },
        { MAKELANGID(LANG_CHINESE, SUBLANG_CHINESE_SIMPLIFIED), &i18n::kZh },
        { MAKELANGID(LANG_CHINESE, SUBLANG_CHINESE_SINGAPORE), &i18n::kZh },
        { LANG_CHINESE_SIMPLIFIED, &i18n::kZh },
        { MAKELANGID(LANG_CHINESE, SUBLANG_CHINESE_TRADITIONAL), &i18n::kZhHant },
        { MAKELANGID(LANG_CHINESE, SUBLANG_CHINESE_HONGKONG), &i18n::kZhHant },
        { MAKELANGID(LANG_CHINESE, SUBLANG_CHINESE_MACAU), &i18n::kZhHant },
        { LANG_CHINESE_TRADITIONAL, &i18n::kZhHant },
        { MAKELANGID(LANG_KOREAN, SUBLANG_KOREAN), &i18n::kKo },
    };
    for (const auto& c : cases) {
        EXPECT_EQ(i18n::StringsForUiLanguage(c.langid), c.expected) << std::hex << c.langid;
    }
}

TEST_F(LocaleTest, UiLanguagePicksTextLocale)
{
    struct Case {
        LANGID langid;
        std::wstring_view expected;
    };
    const Case cases[] = {
        { MAKELANGID(LANG_JAPANESE, SUBLANG_JAPANESE_JAPAN), L"ja-jp" },
        { MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US), L"ja-jp" },
        { MAKELANGID(LANG_CHINESE, SUBLANG_CHINESE_SIMPLIFIED), L"zh-cn" },
        { MAKELANGID(LANG_CHINESE, SUBLANG_CHINESE_TRADITIONAL), L"zh-tw" },
        { LANG_CHINESE_TRADITIONAL, L"zh-tw" },
        { MAKELANGID(LANG_CHINESE, SUBLANG_CHINESE_HONGKONG), L"zh-hk" },
        { MAKELANGID(LANG_CHINESE, SUBLANG_CHINESE_MACAU), L"zh-hk" },
        { MAKELANGID(LANG_KOREAN, SUBLANG_KOREAN), L"ko-kr" },
    };
    for (const auto& c : cases) {
        EXPECT_EQ(i18n::TextLocaleForUiLanguage(c.langid), c.expected) << std::hex << c.langid;
    }
}

TEST_F(LocaleTest, HelpResourceIdsAndLangKeysAreDistinct)
{
    for (const i18n::Strings* a : i18n::kAllStrings) {
        for (const i18n::Strings* b : i18n::kAllStrings) {
            if (a != b) {
                EXPECT_NE(a->help_resource_id, b->help_resource_id);
                EXPECT_NE(a->lang_key, b->lang_key);
            }
        }
    }
}
