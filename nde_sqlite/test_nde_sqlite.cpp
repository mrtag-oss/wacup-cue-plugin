#include "nde_abi.h"
#include "ndestring.h"

#include <windows.h>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <ctime>
#include <string>
#include <vector>

using namespace nde_sqlite;

namespace {

int g_pass = 0;
int g_fail = 0;

#define CHECK(cond, msg) do { \
    if (cond) { \
        ++g_pass; \
    } else { \
        ++g_fail; \
        std::wprintf(L"  [FAIL] line %d: %ls\n", __LINE__, L##msg); \
    } \
} while (0)

struct NdeApi {
    // Ordinals 1..9
    decltype(&NDE_String_WcsnDup)                  StrWcsnDup = nullptr;
    decltype(&NDE_String_LenChecked)               StrLenChecked = nullptr;
    decltype(&NDE_String_Malloc)                   StrMalloc = nullptr;
    decltype(&NDE_String_Release)                  StrRelease = nullptr;
    decltype(&NDE_String_Retain)                   StrRetain = nullptr;
    decltype(&NDE_String_WcsDup)                   StrWcsDup = nullptr;
    decltype(&NDE_String_SetLen)                   StrSetLen = nullptr;
    decltype(&NDE_String_Len)                      StrLen = nullptr;

    // Columns / DB / Table
    decltype(&NDE_ColumnField_GetDataType)         ColGetType = nullptr;
    decltype(&NDE_ColumnField_GetFieldName)        ColGetName = nullptr;
    decltype(&NDE_CreateDatabase)                  CreateDatabase = nullptr;
    decltype(&NDE_Database_CloseTable)             CloseTable = nullptr;
    decltype(&NDE_Database_OpenTable)              OpenTable = nullptr;
    decltype(&NDE_DestroyDatabase)                 DestroyDatabase = nullptr;
    decltype(&NDE_Database_CloseTableAndDestroy)   CloseTableAndDestroy = nullptr;

    // Fields
    decltype(&NDE_Field_GetID)                     FieldGetID = nullptr;
    decltype(&NDE_Field_GetType)                   FieldGetType = nullptr;
    decltype(&NDE_Int64Field_GetValue)             Int64Get = nullptr;
    decltype(&NDE_Int64Field_SetValue)             Int64Set = nullptr;
    decltype(&NDE_IntegerField_GetValue)           IntGet = nullptr;
    decltype(&NDE_IntegerField_SetValue)           IntSet = nullptr;
    decltype(&NDE_StringField_GetString)           StrFieldGet = nullptr;
    decltype(&NDE_StringField_SetNDEString)        StrFieldSetNde = nullptr;
    decltype(&NDE_StringField_SetString)           StrFieldSet = nullptr;

    // Scanner
    decltype(&NDE_Scanner_Delete)                  ScanDelete = nullptr;
    decltype(&NDE_Scanner_DeleteField)             ScanDeleteField = nullptr;
    decltype(&NDE_Scanner_EOF)                     ScanEOF = nullptr;
    decltype(&NDE_Scanner_Edit)                    ScanEdit = nullptr;
    decltype(&NDE_Scanner_First)                   ScanFirst = nullptr;
    decltype(&NDE_Scanner_GetFieldByID)            ScanGetField = nullptr;
    decltype(&NDE_Scanner_GetRecordsCount)         ScanGetCount = nullptr;
    decltype(&NDE_Scanner_LocateFilename)          ScanLocateFile = nullptr;
    decltype(&NDE_Scanner_LocateInteger)           ScanLocateInt = nullptr;
    decltype(&NDE_Scanner_New)                     ScanNew = nullptr;
    decltype(&NDE_Scanner_NewFieldByID)            ScanNewField = nullptr;
    decltype(&NDE_Scanner_Next)                    ScanNext = nullptr;
    decltype(&NDE_Scanner_Post)                    ScanPost = nullptr;
    decltype(&NDE_Scanner_Query)                   ScanQuery = nullptr;
    decltype(&NDE_Scanner_WalkFields)              ScanWalkFields = nullptr;
    decltype(&NDE_Scanner_Fragmentation)           ScanFrag = nullptr;
    decltype(&NDE_Scanner_WalkFilters)             ScanWalkFilters = nullptr;
    decltype(&NDE_Scanner_NewStringFieldByID)      ScanNewStr = nullptr;
    decltype(&NDE_Scanner_NewIntFieldByID)         ScanNewInt = nullptr;
    decltype(&NDE_Scanner_NewInt64FieldByID)       ScanNewInt64 = nullptr;
    decltype(&NDE_Scanner_SetStringValueByID)      ScanSetStr = nullptr;
    decltype(&NDE_Scanner_SetIntValueByID)         ScanSetInt = nullptr;
    decltype(&NDE_Scanner_SetInt64ValueByID)       ScanSetInt64 = nullptr;
    decltype(&NDE_Scanner_DeleteFieldByID)         ScanDeleteFieldByID = nullptr;
    decltype(&NDE_Scanner_Previous)                ScanPrev = nullptr;
    decltype(&NDE_Scanner_DeleteAndPost)           ScanDeleteAndPost = nullptr;
    decltype(&NDE_Scanner_FirstAndLocateString)    ScanFirstLocStr = nullptr;
    decltype(&NDE_Scanner_FirstAndLocateFilename)  ScanFirstLocFile = nullptr;
    decltype(&NDE_Scanner_QueryAndFirst)           ScanQueryAndFirst = nullptr;
    decltype(&NDE_Scanner_GetStringValueByID)      ScanGetStrVal = nullptr;
    decltype(&NDE_Scanner_GetIntValueByID)         ScanGetIntVal = nullptr;
    decltype(&NDE_Scanner_GetInt64ValueByID)       ScanGetInt64Val = nullptr;
    decltype(&NDE_Scanner_SetNDEStringValueByID)   ScanSetNdeStr = nullptr;

    // Table
    decltype(&NDE_Table_AddIndexByIDW)             TableAddIndex = nullptr;
    decltype(&NDE_Table_Compact)                   TableCompact = nullptr;
    decltype(&NDE_Table_CreateScanner)             TableCreateScanner = nullptr;
    decltype(&NDE_Table_CreateScannerEx)           TableCreateScannerEx = nullptr;
    decltype(&NDE_Table_DestroyScanner)            TableDestroyScanner = nullptr;
    decltype(&NDE_Table_GetRecordsCount)           TableGetCount = nullptr;
    decltype(&NDE_Table_NewColumnW)                TableNewCol = nullptr;
    decltype(&NDE_Table_PostColumns)               TablePostCols = nullptr;
    decltype(&NDE_Table_Sync)                      TableSync = nullptr;
    decltype(&NDE_Table_GetColumnByNameW)          TableGetColByName = nullptr;
    decltype(&NDE_Table_GetErrorCount)             TableGetErrorCount = nullptr;
    decltype(&NDE_Database_CompactEx)              CompactEx = nullptr;

    // DateTime & itemRecordW
    decltype(&NDE_DateTime_Parse)                  DateTimeParse = nullptr;
    decltype(&NDE_SetRecordExtendedItem)           SetRecExt = nullptr;
    decltype(&NDE_AllocItemRecords)                AllocItemRecs = nullptr;
    decltype(&NDE_FreeItemRecord)                  FreeItemRec = nullptr;
    decltype(&NDE_CompatStub185)                   Stub185 = nullptr;
    decltype(&NDE_CompatStub186)                   Stub186 = nullptr;
};

template <typename Fn>
bool LoadOrd(HMODULE h, WORD ord, Fn& out) {
    out = reinterpret_cast<Fn>(GetProcAddress(h, MAKEINTRESOURCEA(ord)));
    if (!out) {
        std::wprintf(L"  [FAIL] Missing ordinal @%u\n", static_cast<unsigned>(ord));
        ++g_fail;
        return false;
    }
    ++g_pass;
    return true;
}

bool LoadAllExports(HMODULE h, NdeApi& a) {
    bool ok = true;
    ok &= LoadOrd(h, 1, a.StrWcsnDup);
    ok &= LoadOrd(h, 2, a.StrLenChecked);
    ok &= LoadOrd(h, 3, a.StrMalloc);
    ok &= LoadOrd(h, 4, a.StrRelease);
    ok &= LoadOrd(h, 5, a.StrRetain);
    ok &= LoadOrd(h, 6, a.StrWcsDup);
    ok &= LoadOrd(h, 7, a.StrSetLen);
    ok &= LoadOrd(h, 9, a.StrLen);

    ok &= LoadOrd(h, 83, a.ColGetType);
    ok &= LoadOrd(h, 85, a.ColGetName);
    ok &= LoadOrd(h, 86, a.CreateDatabase);
    ok &= LoadOrd(h, 87, a.CloseTable);
    ok &= LoadOrd(h, 88, a.OpenTable);
    ok &= LoadOrd(h, 89, a.DestroyDatabase);
    ok &= LoadOrd(h, 90, a.FieldGetID);
    ok &= LoadOrd(h, 91, a.FieldGetType);
    ok &= LoadOrd(h, 98, a.Int64Get);
    ok &= LoadOrd(h, 99, a.Int64Set);
    ok &= LoadOrd(h, 101, a.IntGet);
    ok &= LoadOrd(h, 102, a.IntSet);
    ok &= LoadOrd(h, 106, a.ScanDelete);
    ok &= LoadOrd(h, 107, a.ScanDeleteField);
    ok &= LoadOrd(h, 108, a.ScanEOF);
    ok &= LoadOrd(h, 109, a.ScanEdit);
    ok &= LoadOrd(h, 110, a.ScanFirst);
    ok &= LoadOrd(h, 111, a.ScanGetField);
    ok &= LoadOrd(h, 114, a.ScanGetCount);
    ok &= LoadOrd(h, 116, a.ScanLocateFile);
    ok &= LoadOrd(h, 117, a.ScanLocateInt);
    ok &= LoadOrd(h, 121, a.ScanNew);
    ok &= LoadOrd(h, 122, a.ScanNewField);
    ok &= LoadOrd(h, 125, a.ScanNext);
    ok &= LoadOrd(h, 126, a.ScanPost);
    ok &= LoadOrd(h, 127, a.ScanQuery);
    ok &= LoadOrd(h, 130, a.ScanWalkFields);
    ok &= LoadOrd(h, 131, a.StrFieldGet);
    ok &= LoadOrd(h, 132, a.StrFieldSetNde);
    ok &= LoadOrd(h, 133, a.StrFieldSet);
    ok &= LoadOrd(h, 135, a.TableAddIndex);
    ok &= LoadOrd(h, 136, a.TableCompact);
    ok &= LoadOrd(h, 137, a.TableCreateScanner);
    ok &= LoadOrd(h, 138, a.TableDestroyScanner);
    ok &= LoadOrd(h, 141, a.TableGetCount);
    ok &= LoadOrd(h, 143, a.TableNewCol);
    ok &= LoadOrd(h, 144, a.TablePostCols);
    ok &= LoadOrd(h, 146, a.TableSync);
    ok &= LoadOrd(h, 147, a.DateTimeParse);
    ok &= LoadOrd(h, 157, a.TableGetColByName);
    ok &= LoadOrd(h, 158, a.ScanFrag);
    ok &= LoadOrd(h, 161, a.ScanWalkFilters);
    ok &= LoadOrd(h, 162, a.TableCreateScannerEx);
    ok &= LoadOrd(h, 163, a.ScanNewStr);
    ok &= LoadOrd(h, 164, a.ScanNewInt);
    ok &= LoadOrd(h, 165, a.ScanNewInt64);
    ok &= LoadOrd(h, 166, a.ScanSetStr);
    ok &= LoadOrd(h, 167, a.ScanSetInt);
    ok &= LoadOrd(h, 168, a.ScanSetInt64);
    ok &= LoadOrd(h, 169, a.ScanDeleteFieldByID);
    ok &= LoadOrd(h, 170, a.ScanPrev);
    ok &= LoadOrd(h, 171, a.ScanDeleteAndPost);
    ok &= LoadOrd(h, 172, a.CompactEx);
    ok &= LoadOrd(h, 173, a.ScanFirstLocStr);
    ok &= LoadOrd(h, 174, a.ScanFirstLocFile);
    ok &= LoadOrd(h, 175, a.ScanQueryAndFirst);
    ok &= LoadOrd(h, 176, a.ScanGetStrVal);
    ok &= LoadOrd(h, 177, a.ScanGetIntVal);
    ok &= LoadOrd(h, 178, a.ScanGetInt64Val);
    ok &= LoadOrd(h, 179, a.TableGetErrorCount);
    ok &= LoadOrd(h, 180, a.CloseTableAndDestroy);
    ok &= LoadOrd(h, 181, a.SetRecExt);
    ok &= LoadOrd(h, 182, a.AllocItemRecs);
    ok &= LoadOrd(h, 183, a.FreeItemRec);
    ok &= LoadOrd(h, 184, a.ScanSetNdeStr);
    ok &= LoadOrd(h, 185, a.Stub185);
    ok &= LoadOrd(h, 186, a.Stub186);

    // Also verify all 19 named exports match their ordinals
    struct NamedCheck { const char* name; WORD ord; };
    const NamedCheck named[] = {
        {"NDE_CreateDatabase", 86},
        {"NDE_Database_CloseTable", 87},
        {"NDE_Database_OpenTable", 88},
        {"NDE_DestroyDatabase", 89},
        {"NDE_IntegerField_GetValue", 101},
        {"NDE_IntegerField_SetValue", 102},
        {"NDE_Scanner_GetFieldByID", 111},
        {"NDE_Scanner_LocateFilename", 116},
        {"NDE_Scanner_New", 121},
        {"NDE_Scanner_NewFieldByID", 122},
        {"NDE_Scanner_Post", 126},
        {"NDE_StringField_GetString", 131},
        {"NDE_StringField_SetString", 133},
        {"NDE_Table_AddIndexByIDW", 135},
        {"NDE_Table_CreateScanner", 137},
        {"NDE_Table_DestroyScanner", 138},
        {"NDE_Table_NewColumnW", 143},
        {"NDE_Table_PostColumns", 144},
        {"NDE_Table_Sync", 146},
    };
    for (const auto& nc : named) {
        FARPROC pName = GetProcAddress(h, nc.name);
        FARPROC pOrd = GetProcAddress(h, MAKEINTRESOURCEA(nc.ord));
        if (!pName || pName != pOrd) {
            std::wprintf(L"  [FAIL] Named export %hs != ordinal @%u\n", nc.name, nc.ord);
            ++g_fail;
            ok = false;
        } else {
            ++g_pass;
        }
    }
    return ok;
}

bool FileStartsWith(const std::wstring& path, const char* magic, size_t len) {
    HANDLE hf = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) return false;
    std::vector<char> buf(len, 0);
    DWORD rd = 0;
    BOOL ok = ReadFile(hf, buf.data(), static_cast<DWORD>(len), &rd, nullptr);
    CloseHandle(hf);
    return ok && rd == len && std::memcmp(buf.data(), magic, len) == 0;
}

void RemoveFileQuiet(const std::wstring& path) {
    DeleteFileW(path.c_str());
}

void CleanupDbFiles(const std::wstring& dat, const std::wstring& idx) {
    RemoveFileQuiet(dat);
    RemoveFileQuiet(dat + L"-wal");
    RemoveFileQuiet(dat + L"-shm");
    RemoveFileQuiet(dat + L".nde_bak");
    RemoveFileQuiet(idx);
    RemoveFileQuiet(idx + L".nde_bak");
}

struct WalkCtx {
    int count = 0;
    bool saw_filename = false;
    bool saw_filesize = false;
    const NdeApi* api = nullptr;
};

void __cdecl TestWalkCb(nde_field_t f, void* ud) {
    auto* ctx = static_cast<WalkCtx*>(ud);
    ++ctx->count;
    unsigned char id = ctx->api->FieldGetID(f);
    unsigned char ty = ctx->api->FieldGetType(f);
    if (id == 0 && ty == FIELD_FILENAME) ctx->saw_filename = true;
    if (id == 23 && ty == FIELD_INT64) ctx->saw_filesize = true;
}

int g_compact_last_pct = -1;
int g_compact_calls = 0;
void __cdecl TestCompactCb(int pct) {
    g_compact_last_pct = pct;
    ++g_compact_calls;
}

int CountQueryMatches(const NdeApi& a, nde_scanner_t s, const wchar_t* q) {
    unsigned char ok = a.ScanQueryAndFirst(s, q, nullptr);
    if (!ok) return -1;
    int n = 0;
    while (!a.ScanEOF(s)) {
        ++n;
        a.ScanNext(s, nullptr);
    }
    return n;
}

// Helper to build a genuine legacy NDE v1 ("NDETABLE" / "NDEINDEX") file pair
void AppendU8(std::vector<uint8_t>& b, uint8_t v) { b.push_back(v); }
void AppendU16(std::vector<uint8_t>& b, uint16_t v) {
    b.push_back(static_cast<uint8_t>(v & 0xFF));
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
}
void AppendU32(std::vector<uint8_t>& b, uint32_t v) {
    b.push_back(static_cast<uint8_t>(v & 0xFF));
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    b.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    b.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
}
void AppendU64(std::vector<uint8_t>& b, uint64_t v) {
    AppendU32(b, static_cast<uint32_t>(v & 0xFFFFFFFFu));
    AppendU32(b, static_cast<uint32_t>(v >> 32));
}

uint32_t AppendV1Field(std::vector<uint8_t>& dat,
                       uint8_t id, uint8_t type,
                       const std::vector<uint8_t>& payload,
                       uint32_t prev_pos) {
    uint32_t pos = static_cast<uint32_t>(dat.size());
    AppendU8(dat, id);
    AppendU8(dat, type);
    AppendU32(dat, static_cast<uint32_t>(payload.size()));
    AppendU32(dat, 0); // next_pos patched by next field
    AppendU32(dat, prev_pos);
    dat.insert(dat.end(), payload.begin(), payload.end());
    if (prev_pos != 0) {
        // Patch prev field's next_pos at prev_pos + 6
        dat[prev_pos + 6] = static_cast<uint8_t>(pos & 0xFF);
        dat[prev_pos + 7] = static_cast<uint8_t>((pos >> 8) & 0xFF);
        dat[prev_pos + 8] = static_cast<uint8_t>((pos >> 16) & 0xFF);
        dat[prev_pos + 9] = static_cast<uint8_t>((pos >> 24) & 0xFF);
    }
    return pos;
}

std::vector<uint8_t> MakeV1ColPayload(uint8_t col_type, const char* name) {
    std::vector<uint8_t> p;
    AppendU8(p, col_type);
    AppendU8(p, 0); // index_unique
    uint8_t nlen = static_cast<uint8_t>(std::strlen(name));
    AppendU8(p, nlen);
    for (uint8_t i = 0; i < nlen; ++i) p.push_back(static_cast<uint8_t>(name[i]));
    return p;
}

std::vector<uint8_t> MakeV1Utf16BomStr(const wchar_t* s) {
    std::vector<uint8_t> p;
    size_t n = std::wcslen(s);
    uint16_t byte_len = static_cast<uint16_t>((n + 1) * 2);
    AppendU16(p, byte_len);
    AppendU16(p, 0xFEFF);
    for (size_t i = 0; i < n; ++i) AppendU16(p, static_cast<uint16_t>(s[i]));
    return p;
}

std::vector<uint8_t> MakeV1IntPayload(int32_t v) {
    std::vector<uint8_t> p;
    AppendU32(p, static_cast<uint32_t>(v));
    return p;
}

std::vector<uint8_t> MakeV1Int64Payload(int64_t v) {
    std::vector<uint8_t> p;
    AppendU64(p, static_cast<uint64_t>(v));
    return p;
}

bool WriteAllBytes(const std::wstring& path, const std::vector<uint8_t>& data) {
    HANDLE hf = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) return false;
    DWORD wr = 0;
    BOOL ok = WriteFile(hf, data.data(), static_cast<DWORD>(data.size()), &wr, nullptr);
    CloseHandle(hf);
    return ok && wr == data.size();
}

bool CreateSyntheticLegacyV1(const std::wstring& dat_path, const std::wstring& idx_path) {
    std::vector<uint8_t> dat;
    const char sig_dat[8] = {'N','D','E','T','A','B','L','E'};
    dat.insert(dat.end(), sig_dat, sig_dat + 8);

    std::vector<uint32_t> rec_offsets;

    // Record 0: columns
    uint32_t prev = 0;
    uint32_t r0 = AppendV1Field(dat, 0, FIELD_COLUMN, MakeV1ColPayload(FIELD_FILENAME, "filename"), prev); prev = r0;
    prev = AppendV1Field(dat, 1, FIELD_COLUMN, MakeV1ColPayload(FIELD_STRING, "title"), prev);
    prev = AppendV1Field(dat, 2, FIELD_COLUMN, MakeV1ColPayload(FIELD_STRING, "artist"), prev);
    prev = AppendV1Field(dat, 4, FIELD_COLUMN, MakeV1ColPayload(FIELD_INTEGER, "year"), prev);
    prev = AppendV1Field(dat, 23, FIELD_COLUMN, MakeV1ColPayload(FIELD_INT64, "filesize"), prev);
    rec_offsets.push_back(r0);

    // Record 1: indexes
    prev = 0;
    std::vector<uint8_t> idx_p;
    AppendU32(idx_p, 0); // pos
    AppendU8(idx_p, 8);
    const char* iname = "filename";
    idx_p.insert(idx_p.end(), iname, iname + 8);
    uint32_t r1 = AppendV1Field(dat, 0, FIELD_INDEX, idx_p, prev);
    rec_offsets.push_back(r1);

    // Record 2..4: data rows
    struct Row { const wchar_t* fn; const wchar_t* title; const wchar_t* artist; int year; int64_t fsz; };
    const Row rows[] = {
        {L"C:\\Legacy\\Track01.flac", L"Группа крови", L"Кино", 1988, 42000000LL},
        {L"C:\\Legacy\\Track02.wv",   L"Black Betty",  L"Lead Belly", 1939, 6000000000LL},
        {L"C:\\Legacy\\Track03.mp3",  L"Hello World",  L"Test Band", 2025, 8192000LL},
    };
    for (const auto& r : rows) {
        prev = 0;
        uint32_t rpos = AppendV1Field(dat, 0, FIELD_FILENAME, MakeV1Utf16BomStr(r.fn), prev); prev = rpos;
        prev = AppendV1Field(dat, 1, FIELD_STRING, MakeV1Utf16BomStr(r.title), prev);
        prev = AppendV1Field(dat, 2, FIELD_STRING, MakeV1Utf16BomStr(r.artist), prev);
        prev = AppendV1Field(dat, 4, FIELD_INTEGER, MakeV1IntPayload(r.year), prev);
        prev = AppendV1Field(dat, 23, FIELD_INT64, MakeV1Int64Payload(r.fsz), prev);
        rec_offsets.push_back(rpos);
    }

    // Build NDEINDEX v1
    std::vector<uint8_t> idx;
    const char sig_idx[8] = {'N','D','E','I','N','D','E','X'};
    idx.insert(idx.end(), sig_idx, sig_idx + 8);
    AppendU32(idx, static_cast<uint32_t>(rec_offsets.size()));
    AppendU32(idx, 255); // PRIMARY_INDEX id
    for (size_t i = 0; i < rec_offsets.size(); ++i) {
        AppendU32(idx, rec_offsets[i]);
        AppendU32(idx, static_cast<uint32_t>(i));
    }

    return WriteAllBytes(dat_path, dat) && WriteAllBytes(idx_path, idx);
}

void TestNdeString(const NdeApi& a) {
    std::wprintf(L"[Test 1] ndestring refcounted pool...\n");
    CHECK(a.StrWcsDup(nullptr) == nullptr, "WcsDup(nullptr) == nullptr");
    CHECK(a.StrWcsDup(L"") == nullptr, "WcsDup(empty) == nullptr");
    CHECK(a.StrWcsDup(reinterpret_cast<const wchar_t*>(1)) == nullptr, "WcsDup(small int) == nullptr");
    CHECK(a.StrLen(nullptr) == 0, "StrLen(nullptr) == 0");
    CHECK(a.StrLenChecked(nullptr) == 0, "StrLenChecked(nullptr) == 0");

    wchar_t* s = a.StrWcsDup(L"Привет, NDE!");
    CHECK(s != nullptr, "WcsDup returned non-null");
    CHECK(std::wcscmp(s, L"Привет, NDE!") == 0, "WcsDup content matches");
    CHECK(a.StrLen(s) == 12, "StrLen == 12");
    CHECK(a.StrLenChecked(s) == 12, "StrLenChecked == 12");

    auto* hdr = reinterpret_cast<NdeStringHeader*>(s) - 1;
    CHECK(hdr->refcount == 1, "initial refcount == 1");
    CHECK(hdr->char_len == 12, "header char_len == 12");

    wchar_t* r = a.StrRetain(s);
    CHECK(r == s && hdr->refcount == 2, "Retain increments refcount to 2");
    a.StrRelease(s);
    CHECK(hdr->refcount == 1, "first Release decrements refcount to 1");
    a.StrSetLen(s, 6);
    CHECK(a.StrLen(s) == 6, "SetLen updates char_len");
    a.StrRelease(s);

    wchar_t* sub = a.StrWcsnDup(L"ABCDEFGH", 4);
    CHECK(sub && std::wcscmp(sub, L"ABCD") == 0 && a.StrLen(sub) == 4, "WcsnDup truncates accurately");
    a.StrRelease(sub);

    wchar_t* m = a.StrMalloc(20);
    CHECK(m != nullptr && a.StrLen(m) == 20 && m[0] == L'\0', "StrMalloc takes char count");
    std::wcscpy(m, L"12345678901234567890");
    CHECK(std::wcslen(m) == 20, "StrMalloc holds 20 wchar_t + NUL");
    a.StrRelease(m);
}

void TestItemRecordW(const NdeApi& a) {
    std::wprintf(L"[Test 2] itemRecordW helpers (@181/@182/@183)...\n");
    void* recs = a.AllocItemRecs(2);
    CHECK(recs != nullptr, "AllocItemRecords(2) non-null");

#ifdef _WIN64
    constexpr size_t kRecSize = kItemRecordWSizeX64; // 0xF0 (240 bytes)
    constexpr size_t kExtOff = 0xA0;
    constexpr size_t kCatOff = 0xA8;
#else
    constexpr size_t kRecSize = kItemRecordWSizeX86; // 0x80 (128 bytes)
    constexpr size_t kExtOff = 0x78;
    constexpr size_t kCatOff = 0x7C;
#endif

    auto* base = static_cast<uint8_t*>(recs);
    bool all_zero = true;
    for (size_t i = 0; i < 2 * kRecSize; ++i) {
        if (base[i] != 0) { all_zero = false; break; }
    }
    CHECK(all_zero, "AllocItemRecords(2) zero-initialized full 2*kRecSize bytes");

    const wchar_t* kKey1 = L"ispodcast";
    const wchar_t* kKey2 = L"customtag";
    const wchar_t* kKey3 = L"owned";

    auto** ptrs = static_cast<wchar_t**>(recs);
    ptrs[0] = a.StrWcsDup(L"C:\\Music\\a.flac");
    ptrs[1] = a.StrWcsDup(L"Track Title");

    wchar_t* cat_str = a.StrWcsDup(L"Music");
    auto* cat_hdr = reinterpret_cast<NdeStringHeader*>(cat_str) - 1;
    *reinterpret_cast<wchar_t**>(base + kCatOff) = a.StrRetain(cat_str);
    CHECK(cat_hdr->refcount == 2, "category retained refcount == 2");

#ifdef _WIN64
    wchar_t* pchan_str = a.StrWcsDup(L"PodChan");
    wchar_t* dir_str = a.StrWcsDup(L"DirectorName");
    wchar_t* prod_str = a.StrWcsDup(L"ProducerName");
    wchar_t* art_str = a.StrWcsDup(L"image/jpeg");
    auto* pchan_hdr = reinterpret_cast<NdeStringHeader*>(pchan_str) - 1;
    auto* dir_hdr = reinterpret_cast<NdeStringHeader*>(dir_str) - 1;
    auto* prod_hdr = reinterpret_cast<NdeStringHeader*>(prod_str) - 1;
    auto* art_hdr = reinterpret_cast<NdeStringHeader*>(art_str) - 1;
    *reinterpret_cast<wchar_t**>(base + 0xC8) = a.StrRetain(pchan_str);
    *reinterpret_cast<wchar_t**>(base + 0xD0) = a.StrRetain(dir_str);
    *reinterpret_cast<wchar_t**>(base + 0xD8) = a.StrRetain(prod_str);
    *reinterpret_cast<wchar_t**>(base + 0xE0) = a.StrRetain(art_str);
    *reinterpret_cast<uint16_t*>(base + 0xE8) = 600;
    *reinterpret_cast<uint16_t*>(base + 0xEA) = 600;
    *reinterpret_cast<int8_t*>(base + 0xEC) = 2;
#endif

    // Put a sentinel string in record 1 to ensure FreeItemRecord(record 0) doesn't touch record 1
    auto** ptrs1 = reinterpret_cast<wchar_t**>(base + kRecSize);
    ptrs1[0] = a.StrWcsDup(L"C:\\Music\\b.flac");

    a.SetRecExt(recs, kKey1, L"0", -1, 0, 0);
    a.SetRecExt(recs, kKey2, L"12345678", 4, 0, 0);

    wchar_t* shared_val = a.StrWcsDup(L"RetainedValue");
    auto* hdr = reinterpret_cast<NdeStringHeader*>(shared_val) - 1;
    a.SetRecExt(recs, kKey1, shared_val, -1, 0, 1); // replace kKey1 & retain
    CHECK(hdr->refcount == 2, "SetRecExt retain_src incremented refcount");

    wchar_t* moved_val = a.StrWcsDup(L"MovedValue");
    a.SetRecExt(recs, kKey3, moved_val, -1, 1, 1); // retain + release_src => net refcount 1 owned by record

    // Inspect extended_info slot
    struct Pair { const wchar_t* k; wchar_t* v; };
    Pair* arr = *reinterpret_cast<Pair**>(base + kExtOff);
    CHECK(arr != nullptr, "extended_info allocated");
    CHECK(arr[0].k == kKey1 && arr[0].v == shared_val, "ext[0] updated to shared_val");
    CHECK(arr[1].k == kKey2 && arr[1].v && std::wcscmp(arr[1].v, L"1234") == 0, "ext[1] truncated to len=4");
    CHECK(arr[2].k == kKey3 && arr[2].v && std::wcscmp(arr[2].v, L"MovedValue") == 0, "ext[2] moved cleanly");
    CHECK(arr[3].k == nullptr, "ext list NULL-terminated");

    a.FreeItemRec(recs);
    bool rec0_zero = true;
    for (size_t i = 0; i < kRecSize; ++i) {
        if (base[i] != 0) { rec0_zero = false; break; }
    }
    CHECK(rec0_zero, "FreeItemRecord zeroed full kRecSize bytes of record 0");
    CHECK(ptrs1[0] != nullptr && std::wcscmp(ptrs1[0], L"C:\\Music\\b.flac") == 0, "FreeItemRecord left record 1 untouched");
    CHECK(hdr->refcount == 1, "FreeItemRecord released retained extended value");
    CHECK(cat_hdr->refcount == 1, "FreeItemRecord released category");
    a.StrRelease(shared_val);
    a.StrRelease(cat_str);

#ifdef _WIN64
    CHECK(pchan_hdr->refcount == 1, "FreeItemRecord released x64 podcastchannel (+0xC8)");
    CHECK(dir_hdr->refcount == 1, "FreeItemRecord released x64 director (+0xD0)");
    CHECK(prod_hdr->refcount == 1, "FreeItemRecord released x64 producer (+0xD8)");
    CHECK(art_hdr->refcount == 1, "FreeItemRecord released x64 artworktype (+0xE0)");
    a.StrRelease(pchan_str);
    a.StrRelease(dir_str);
    a.StrRelease(prod_str);
    a.StrRelease(art_str);
#endif

    a.FreeItemRec(base + kRecSize);
    CHECK(ptrs1[0] == nullptr, "FreeItemRecord freed record 1");

    // Free array itself using standard WinampHeapFree fallback (in standalone mode CRT free)
    std::free(recs);
}

void TestCoreDatabaseAndQueries(const NdeApi& a, const std::wstring& tmp_dir) {
    std::wprintf(L"[Test 3-8] SQLite CRUD, queries, deletes, locates, dates, compact...\n");
    std::wstring dat = tmp_dir + L"\\test_ml.dat";
    std::wstring idx = tmp_dir + L"\\test_ml.idx";
    CleanupDbFiles(dat, idx);

    nde_database_t db = a.CreateDatabase();
    CHECK(db != nullptr, "CreateDatabase");
    nde_table_t tbl = a.OpenTable(db, dat.c_str(), idx.c_str(), NDE_OPEN_ALWAYS, NDE_CACHE);
    CHECK(tbl != nullptr, "OpenTable fresh SQLite DB");
    CHECK(a.TableGetErrorCount(tbl) == 0, "GetErrorCount == 0");

    // Create ml_ll-like schema
    nde_column_t c0 = a.TableNewCol(tbl, 0,  L"filename",  FIELD_FILENAME);
    a.TableNewCol(tbl, 1,  L"title",     FIELD_STRING);
    a.TableNewCol(tbl, 2,  L"artist",    FIELD_STRING);
    a.TableNewCol(tbl, 3,  L"album",     FIELD_STRING);
    a.TableNewCol(tbl, 4,  L"year",      FIELD_INTEGER);
    a.TableNewCol(tbl, 5,  L"genre",     FIELD_STRING);
    a.TableNewCol(tbl, 8,  L"length",    FIELD_LENGTH);
    a.TableNewCol(tbl, 11, L"playcount", FIELD_INTEGER);
    a.TableNewCol(tbl, 12, L"lastplay",  FIELD_DATETIME);
    a.TableNewCol(tbl, 13, L"rating",    FIELD_INTEGER);
    a.TableNewCol(tbl, 23, L"filesize",  FIELD_INT64);
    a.TableNewCol(tbl, 24, L"dateadded", FIELD_DATETIME);
    a.TableNewCol(tbl, 25, L"ispodcast", FIELD_INTEGER);
    a.TableNewCol(tbl, 26, L"type",      FIELD_INTEGER);
    a.TablePostCols(tbl);
    a.TableAddIndex(tbl, 0, L"filename");

    CHECK(c0 != nullptr, "NewColumnW returned handle");
    CHECK(a.ColGetType(c0) == FIELD_FILENAME, "ColumnField_GetDataType == FIELD_FILENAME");
    CHECK(std::wcscmp(a.ColGetName(c0), L"filename") == 0, "ColumnField_GetFieldName == filename");
    nde_column_t found_col = a.TableGetColByName(tbl, L"FILESIZE");
    CHECK(found_col != nullptr && a.ColGetType(found_col) == FIELD_INT64, "GetColumnByNameW case-insensitive");

    const int64_t now_ts = static_cast<int64_t>(std::time(nullptr));
    nde_scanner_t s = a.TableCreateScanner(tbl);
    CHECK(s != nullptr, "CreateScanner");

    // Record 1: Cyrillic FLAC, missing ispodcast & lastplay (NULL)
    a.ScanNew(s);
    a.ScanSetStr(s, 0, L"C:\\Music\\Кино\\01 Группа крови.flac");
    a.ScanSetStr(s, 1, L"Группа крови");
    a.ScanSetStr(s, 2, L"Кино");
    a.ScanSetStr(s, 3, L"Группа крови");
    a.ScanSetInt(s, 4, 1988);
    a.ScanSetStr(s, 5, L"Rock");
    a.ScanSetInt(s, 8, 285); // 4:45
    a.ScanSetInt(s, 11, 10);
    a.ScanSetInt64(s, 23, 5000000000LL); // > 4GB int64 test
    a.ScanSetInt(s, 24, static_cast<int>(now_ts - 3600)); // 1 hour ago
    a.ScanPost(s);

    // Record 2: Lead Belly WV via field objects + NDE string
    a.ScanNew(s);
    nde_field_t f0 = a.ScanNewField(s, 0);
    a.StrFieldSet(f0, L"C:\\Music\\Lead Belly\\01 Black Betty.wv");
    wchar_t* nde_title = a.StrWcsDup(L"Black Betty");
    a.ScanSetNdeStr(s, 1, nde_title);
    a.StrRelease(nde_title);
    a.ScanNewStr(s, 2, L"Lead Belly");
    a.ScanNewStr(s, 3, L"Smithsonian");
    a.ScanNewInt(s, 4, 1939);
    a.ScanNewStr(s, 5, L"Blues");
    a.ScanNewInt(s, 8, 125); // 2:05
    a.ScanNewInt(s, 11, 3);
    a.ScanNewInt(s, 12, static_cast<int>(now_ts - 86400 * 2)); // 2 days ago
    a.ScanNewInt64(s, 23, 25000000LL);
    a.ScanNewInt(s, 24, static_cast<int>(now_ts - 86400 * 10)); // 10 days ago
    a.ScanNewInt(s, 25, 0);
    a.ScanNewInt(s, 26, 0);
    a.ScanPost(s);

    // Record 3: Podcast MP3
    a.ScanNew(s);
    a.ScanSetStr(s, 0, L"D:\\Podcasts\\Episode01.mp3");
    a.ScanSetStr(s, 1, L"Tech Podcast Ep 1");
    a.ScanSetStr(s, 2, L"Podcast Host");
    a.ScanSetInt(s, 4, 2025);
    a.ScanSetStr(s, 5, L"Podcast");
    a.ScanSetInt(s, 8, 1800);
    a.ScanSetInt(s, 12, static_cast<int>(now_ts - 86400 * 30)); // 30 days ago
    a.ScanSetInt(s, 24, static_cast<int>(now_ts - 86400 * 30));
    a.ScanSetInt(s, 25, 1);
    a.ScanSetInt(s, 26, 0);
    a.ScanPost(s);

    // Record 4: CUE virtual track
    a.ScanNew(s);
    a.ScanSetStr(s, 0, L"C:\\Music\\Album\\Album.wv#01.cue");
    a.ScanSetStr(s, 1, L"Hammer Ring");
    a.ScanSetStr(s, 2, L"Lead Belly");
    a.ScanSetInt(s, 4, 1939);
    a.ScanSetInt(s, 8, 210); // 3:30
    a.ScanSetInt(s, 24, static_cast<int>(now_ts - 86400)); // 1 day ago
    a.ScanPost(s);

    // Records 5 & 6: Temp records to test DeleteAndPost loop
    for (int i = 0; i < 2; ++i) {
        a.ScanNew(s);
        wchar_t fn[128];
        std::swprintf(fn, 128, L"C:\\Temp\\del_%d.mp3", i);
        a.ScanSetStr(s, 0, fn);
        a.ScanSetStr(s, 2, L"TempArtist");
        a.ScanSetInt(s, 4, 2000);
        a.ScanPost(s);
    }

    CHECK(a.TableGetCount(tbl) == 6, "TableGetRecordsCount == 6");
    CHECK(a.ScanGetCount(s) == 6, "ScannerGetRecordsCount == 6");
    CHECK(a.ScanGetCount(tbl) == 6, "ScannerGetRecordsCount(table) == 6");

    a.TableSync(tbl);
    a.TableDestroyScanner(tbl, s);
    a.CloseTable(db, tbl);
    a.DestroyDatabase(db);

    // Verify genuine SQLite 3 database header on disk!
    CHECK(FileStartsWith(dat, "SQLite format 3\0", 16), "library file is genuine SQLite format 3");

    // Reopen and verify persistence + WalkFields + int64 + queries
    db = a.CreateDatabase();
    tbl = a.OpenTable(db, dat.c_str(), idx.c_str(), NDE_OPEN_ALWAYS, NDE_CACHE);
    CHECK(tbl != nullptr && a.TableGetCount(tbl) == 6, "Reopened SQLite DB has 6 records");

    s = a.TableCreateScannerEx(tbl);
    CHECK(s != nullptr, "CreateScannerEx");

    // Forward & backward iteration
    a.ScanFirst(s, nullptr);
    int fwd = 0;
    while (!a.ScanEOF(s)) {
        if (fwd == 0) {
            CHECK(a.ScanGetInt64Val(s, 23, -1) == 5000000000LL, "int64 > 4GB persisted accurately");
            CHECK(a.ScanGetIntVal(s, 13, 99) == 99, "missing int field returns default");
            wchar_t empty_def[] = L"";
            CHECK(std::wcscmp(a.ScanGetStrVal(s, 1, empty_def), L"Группа крови") == 0, "Cyrillic title persisted");
            WalkCtx wctx;
            wctx.api = &a;
            a.ScanWalkFields(s, TestWalkCb, &wctx);
            CHECK(wctx.count == 10 && wctx.saw_filename && wctx.saw_filesize, "WalkFields visited all 10 fields");
        }
        ++fwd;
        a.ScanNext(s, nullptr);
    }
    CHECK(fwd == 6, "Forward scan visited all 6 records");

    // LocateFilename (case-insensitive Cyrillic)
    int ns = FIRST_RECORD;
    int found = a.ScanLocateFile(s, 0, FIRST_RECORD,
                                 const_cast<wchar_t*>(L"c:\\music\\кино\\01 группа крови.flac"), &ns);
    CHECK(found == 1, "LocateFilename matched Cyrillic case-insensitively");
    CHECK(a.ScanGetIntVal(s, 4, 0) == 1988, "LocateFilename positioned on Kino 1988");

    // LocateInteger multi-match loop (year == 1939 should match 2 rows)
    int matches_1939 = 0;
    int from = FIRST_RECORD;
    ns = FIRST_RECORD;
    while (a.ScanLocateInt(s, 4, from, 1939, &ns)) {
        ++matches_1939;
        from = ns + 1;
    }
    CHECK(matches_1939 == 2, "LocateInteger multi-match found both 1939 tracks");

    // FirstAndLocateString & FirstAndLocateFilename
    CHECK(a.ScanFirstLocStr(s, 2, FIRST_RECORD, L"lead belly", nullptr) == 1, "FirstAndLocateString");
    wchar_t* loc_fn = a.StrWcsDup(L"C:\\Music\\Album\\Album.wv#01.cue");
    CHECK(a.ScanFirstLocFile(s, 0, FIRST_RECORD, loc_fn, 1, nullptr) == 1, "FirstAndLocateFilename(is_nde=1)");
    a.StrRelease(loc_fn);

    // Edit & DeleteFieldByID on Record 4
    a.ScanEdit(s);
    a.ScanSetInt(s, 13, 5); // rating = 5
    a.ScanPost(s);
    CHECK(a.ScanGetIntVal(s, 13, 0) == 5, "Edit + Post updated rating=5");
    a.ScanEdit(s);
    a.ScanDeleteFieldByID(s, 13);
    a.ScanPost(s);
    CHECK(a.ScanGetField(s, 13) == nullptr, "DeleteFieldByID removed rating field");

    // DeleteAndPost loop removing both TempArtist records
    CHECK(a.ScanQueryAndFirst(s, L"artist = \"TempArtist\"", nullptr) == 1, "Query TempArtist");
    int deleted_cnt = 0;
    while (!a.ScanEOF(s)) {
        a.ScanDeleteAndPost(s, 0);
        ++deleted_cnt;
        a.ScanNext(s, nullptr);
    }
    CHECK(deleted_cnt == 2, "DeleteAndPost loop deleted both TempArtist rows");
    CHECK(a.TableGetCount(tbl) == 4, "4 records remain after DeleteAndPost");

    // NDE Query Engine comprehensive suite (on the 4 remaining tracks)
    CHECK(CountQueryMatches(a, s, L"") == 4, "Empty query matches all 4");
    CHECK(CountQueryMatches(a, s, L"artist = \"Lead Belly\"") == 2, "artist = Lead Belly (2)");
    CHECK(CountQueryMatches(a, s, L"artist == \"lead belly\"") == 2, "artist == case-insensitive (2)");
    CHECK(CountQueryMatches(a, s, L"artist IS \"КИНО\"") == 1, "artist IS Cyrillic case-insensitive (1)");
    CHECK(CountQueryMatches(a, s, L"artist != \"Lead Belly\"") == 2, "artist != Lead Belly (2)");
    CHECK(CountQueryMatches(a, s, L"title HAS \"крови\"") == 1, "title HAS Cyrillic (1)");
    CHECK(CountQueryMatches(a, s, L"title NOTHAS \"крови\"") == 3, "title NOTHAS Cyrillic (3)");
    CHECK(CountQueryMatches(a, s, L"filename BEGINS \"C:\\Music\\\"") == 3, "BEGINS with trailing backslash (3)");
    CHECK(CountQueryMatches(a, s, L"filename BEGINSLIKE \"C:\\Music\\\"") == 3, "BEGINSLIKE with trailing backslash (3)");
    CHECK(CountQueryMatches(a, s, L"filename ENDS \".flac\"") == 1, "ENDS .flac (1)");
    CHECK(CountQueryMatches(a, s, L"title LIKE \"The Black Betty\"") == 1, "LIKE leading-The normalized title match (1)");
    CHECK(CountQueryMatches(a, s, L"filename LIKE \"c:/music/lead belly/01 black betty.wv\"") == 1, "LIKE slash-normalized filename match (1)");
    CHECK(CountQueryMatches(a, s, L"extension = \"flac\"") == 1, "extension = flac (1)");
    CHECK(CountQueryMatches(a, s, L"extension = \"cue\"") == 1, "extension = cue (1)");
    CHECK(CountQueryMatches(a, s, L"ispodcast = \"0\"") == 3, "ispodcast = \"0\" includes NULL rows (3)");
    CHECK(CountQueryMatches(a, s, L"ispodcast != 0") == 1, "ispodcast != 0 excludes NULL rows (1)");
    CHECK(CountQueryMatches(a, s, L"lastplay ISEMPTY") == 2, "lastplay ISEMPTY (2)");
    CHECK(CountQueryMatches(a, s, L"lastplay ISNOTEMPTY") == 2, "lastplay ISNOTEMPTY (2)");
    CHECK(CountQueryMatches(a, s, L"lastplay < [7 days ago]") == 1, "lastplay < [7 days ago] excludes NULL (1)");
    CHECK(CountQueryMatches(a, s, L"dateadded > [3 days ago]") == 2, "dateadded > [3 days ago] (2)");
    CHECK(CountQueryMatches(a, s, L"length > 3:00") == 3, "length > 3:00 (3)");
    CHECK(CountQueryMatches(a, s, L"length >= 3:30 & length <= 5:00") == 2, "MM:SS range with single & (2)");
    CHECK(CountQueryMatches(a, s, L"(artist = \"Кино\" | artist = \"Lead Belly\") & year >= 1988") == 1, "single | and & precedence (1)");
    CHECK(CountQueryMatches(a, s, L"((type = \"0\") | (type ISEMPTY)) & ((ispodcast = \"0\") | (ispodcast ISEMPTY))") == 3, "ml_ll audio view query (3)");
    CHECK(CountQueryMatches(a, s, L"!(genre = \"Podcast\")") == 3, "NOT with NULL genre (3)");

    // Invalid query returns 0 and EOF = 1
    CHECK(a.ScanQuery(s, L"artist = \"unclosed") == 0, "Malformed query returns 0");
    CHECK(a.ScanEOF(s) == 1, "Malformed query sets EOF=1");

    // DateTime_Parse (@147)
    struct tm base_tm = {};
    base_tm.tm_year = 2026 - 1900;
    base_tm.tm_mon = 5; // June
    base_tm.tm_mday = 15;
    base_tm.tm_hour = 12;
    base_tm.tm_min = 0;
    base_tm.tm_sec = 0;
    base_tm.tm_isdst = -1;
    int64_t base_ts = static_cast<int64_t>(std::mktime(&base_tm));

    NdeTimeParseOut tp = {};
    int64_t r_now = a.DateTimeParse(base_ts, L"[now]", &tp);
    CHECK(r_now == base_ts && tp.is_relative == 1, "DateTimeParse [now]");
    int64_t r_2w = a.DateTimeParse(base_ts, L"[2 weeks ago]", &tp);
    CHECK(r_2w == base_ts - 14 * 86400, "DateTimeParse [2 weeks ago]");
    int64_t r_iso = a.DateTimeParse(base_ts, L"[2026-01-15]", &tp);
    CHECK(r_iso > 0 && tp.year == 2026 && tp.month == 0 && tp.day == 15, "DateTimeParse [2026-01-15]");

    // Fragmentation & CompactEx
    float frag = a.ScanFrag(s);
    CHECK(frag >= 0.0f && frag <= 100.0f, "Fragmentation in [0, 100]");
    a.TableDestroyScanner(tbl, s);

    int prog = 0;
    g_compact_last_pct = -1;
    g_compact_calls = 0;
    a.CompactEx(db, tbl, &prog, TestCompactCb);
    CHECK(prog == 100 && g_compact_last_pct == 100 && g_compact_calls >= 1, "CompactEx reported 100%");
    CHECK(a.TableGetCount(tbl) == 4, "CompactEx preserved all 4 records");

    // Verify immediate WAL commit durability without calling Sync (simulates ml_ll single-file add + fast exit)
    nde_scanner_t s_dur = a.TableCreateScanner(tbl);
    a.ScanNew(s_dur);
    a.ScanSetStr(s_dur, 0, L"C:\\Music\\SingleTrack.flac");
    a.ScanSetStr(s_dur, 1, L"Single Track");
    a.ScanPost(s_dur); // intentionally NO NDE_Table_Sync!
    a.TableDestroyScanner(tbl, s_dur);

    nde_database_t db2 = a.CreateDatabase();
    nde_table_t tbl2 = a.OpenTable(db2, dat.c_str(), idx.c_str(), 0, NDE_CACHE);
    CHECK(tbl2 != nullptr && a.TableGetCount(tbl2) == 5, "Single-file Post immediately durable without Sync");
    a.CloseTableAndDestroy(db2, tbl2);

    a.CloseTableAndDestroy(db, tbl);
    CleanupDbFiles(dat, idx);
}

void TestMemIndexAndMultiHandle(const NdeApi& a, const std::wstring& tmp_dir) {
    std::wprintf(L"[Test 8b] In-memory text index mutations, duplicates, Unicode, and multi-handle sync...\n");
    std::wstring dat = tmp_dir + L"\\memidx_test.dat";
    std::wstring idx = tmp_dir + L"\\memidx_test.idx";
    CleanupDbFiles(dat, idx);

    nde_database_t db = a.CreateDatabase();
    nde_table_t tbl = a.OpenTable(db, dat.c_str(), idx.c_str(), NDE_OPEN_ALWAYS, NDE_CACHE);
    CHECK(tbl != nullptr, "MemIdx OpenTable");
    a.TableNewCol(tbl, 0, L"filename", FIELD_FILENAME);
    a.TableNewCol(tbl, 1, L"title", FIELD_STRING);
    a.TableNewCol(tbl, 2, L"playcount", FIELD_INTEGER);
    a.TablePostCols(tbl);
    a.TableAddIndex(tbl, 0, L"filename");

    nde_scanner_t s = a.TableCreateScanner(tbl);
    // Insert ASCII, Cyrillic, and typographic Unicode quote paths + duplicate key
    auto insertRow = [&](const wchar_t* fn, const wchar_t* title, int pc) {
        a.ScanNew(s);
        a.ScanSetStr(s, 0, fn);
        a.ScanSetStr(s, 1, title);
        a.ScanSetInt(s, 2, pc);
        a.ScanPost(s);
    };
    insertRow(L"C:\\Music\\01. Black Betty.mp3", L"Black Betty", 1);
    insertRow(L"C:\\Музыка\\Кино\\02. Группа крови.flac", L"Группа крови", 2);
    insertRow(L"C:\\Music\\James \x201CIron Head\x201D Baker\\03. Track.mp3", L"Track 3", 3);
    insertRow(L"C:\\Music\\dup.flac", L"Dup 1", 10);
    insertRow(L"C:\\MUSIC\\DUP.FLAC", L"Dup 2", 20);

    // Case-insensitive hits & miss
    CHECK(a.ScanFirstLocFile(s, 0, FIRST_RECORD, L"c:\\music\\01. black betty.mp3", 0, nullptr) == 1, "MemIdx ASCII hit");
    CHECK(a.ScanFirstLocFile(s, 0, FIRST_RECORD, L"c:\\музыка\\кино\\02. группа крови.flac", 0, nullptr) == 1, "MemIdx Cyrillic hit");
    CHECK(a.ScanFirstLocFile(s, 0, FIRST_RECORD, L"c:\\music\\james \x201ciron head\x201d baker\\03. track.mp3", 0, nullptr) == 1, "MemIdx Unicode quote hit");
    CHECK(a.ScanFirstLocFile(s, 0, FIRST_RECORD, L"C:\\Music\\nonexistent.mp3", 0, nullptr) == 0, "MemIdx miss");

    // Multi-match loop over duplicate folded key
    int dup_hits = 0, dup_sum = 0, from = FIRST_RECORD, ns = FIRST_RECORD;
    while (a.ScanFirstLocFile(s, 0, from, L"c:\\music\\dup.flac", 0, &ns)) {
        ++dup_hits;
        dup_sum += a.ScanGetIntVal(s, 2, 0);
        from = ns + 1;
    }
    CHECK(dup_hits == 2 && dup_sum == 30, "MemIdx multi-match loop returned both duplicate rows in order");

    // Non-indexed UPDATE keeps key intact
    CHECK(a.ScanFirstLocFile(s, 0, FIRST_RECORD, L"C:\\Music\\01. Black Betty.mp3", 0, nullptr) == 1, "Locate before playcount UPDATE");
    a.ScanEdit(s);
    a.ScanSetInt(s, 2, 42);
    a.ScanPost(s);
    CHECK(a.ScanFirstLocFile(s, 0, FIRST_RECORD, L"C:\\Music\\01. Black Betty.mp3", 0, nullptr) == 1 &&
          a.ScanGetIntVal(s, 2, 0) == 42, "MemIdx hit after non-indexed UPDATE");

    // Indexed filename RENAME updates old -> miss, new -> hit
    a.ScanEdit(s);
    a.ScanSetStr(s, 0, L"C:\\Music\\01. Renamed.mp3");
    a.ScanPost(s);
    CHECK(a.ScanFirstLocFile(s, 0, FIRST_RECORD, L"C:\\Music\\01. Black Betty.mp3", 0, nullptr) == 0, "MemIdx old key removed after rename");
    CHECK(a.ScanFirstLocFile(s, 0, FIRST_RECORD, L"c:\\music\\01. renamed.mp3", 0, nullptr) == 1 &&
          a.ScanGetIntVal(s, 2, 0) == 42, "MemIdx new key hit after rename");

    // Delete removes key from index
    a.ScanDeleteAndPost(s, 1);
    CHECK(a.ScanFirstLocFile(s, 0, FIRST_RECORD, L"C:\\Music\\01. Renamed.mp3", 0, nullptr) == 0, "MemIdx key removed after Delete");

    // Multi-handle concurrent visibility: open second handle, insert, verify first sees it while open AND after second closes
    nde_database_t db2 = a.CreateDatabase();
    nde_table_t tbl2 = a.OpenTable(db2, dat.c_str(), idx.c_str(), 0, NDE_CACHE);
    CHECK(tbl2 != nullptr, "Second concurrent handle opened");
    nde_scanner_t s2 = a.TableCreateScanner(tbl2);
    a.ScanNew(s2);
    a.ScanSetStr(s2, 0, L"C:\\Music\\FromHandle2.mp3");
    a.ScanSetStr(s2, 1, L"From Handle 2");
    a.ScanSetInt(s2, 2, 77);
    a.ScanPost(s2);
    a.TableDestroyScanner(tbl2, s2);

    // While handle 2 is still open, handle 1 bypasses mem-index and sees row via SQLite
    CHECK(a.ScanFirstLocFile(s, 0, FIRST_RECORD, L"c:\\music\\fromhandle2.mp3", 0, nullptr) == 1 &&
          a.ScanGetIntVal(s, 2, 0) == 77, "Handle 1 sees Handle 2 insert while both open");
    a.CloseTableAndDestroy(db2, tbl2);

    // After handle 2 closes, handle 1 detects generation change, rebuilds mem-index, and still finds both old & new rows
    CHECK(a.ScanFirstLocFile(s, 0, FIRST_RECORD, L"c:\\music\\fromhandle2.mp3", 0, nullptr) == 1 &&
          a.ScanGetIntVal(s, 2, 0) == 77, "Handle 1 sees Handle 2 insert after Handle 2 closes (rebuilt mem-index)");
    CHECK(a.ScanFirstLocFile(s, 0, FIRST_RECORD, L"c:\\музыка\\кино\\02. группа крови.flac", 0, nullptr) == 1, "Handle 1 still finds Cyrillic row after rebuild");

    a.TableDestroyScanner(tbl, s);
    a.CloseTableAndDestroy(db, tbl);
    CleanupDbFiles(dat, idx);
}

void TestQueryPercentUnescaping(const NdeApi& a, const std::wstring& tmp_dir) {
    std::wprintf(L"[Test 8c] NDE query percent-unescaping (%%27, %%22, %%25, %%, UTF-8 %%XX, lone %%)...\n");
    std::wstring dat = tmp_dir + L"\\pct_test.dat";
    std::wstring idx = tmp_dir + L"\\pct_test.idx";
    CleanupDbFiles(dat, idx);

    nde_database_t db = a.CreateDatabase();
    nde_table_t tbl = a.OpenTable(db, dat.c_str(), idx.c_str(), NDE_OPEN_ALWAYS, NDE_CACHE);
    CHECK(tbl != nullptr, "Pct OpenTable");
    a.TableNewCol(tbl, 0, L"filename", FIELD_FILENAME);
    a.TableNewCol(tbl, 1, L"title", FIELD_STRING);
    a.TableNewCol(tbl, 2, L"artist", FIELD_STRING);
    a.TableNewCol(tbl, 3, L"album", FIELD_STRING);
    a.TableNewCol(tbl, 4, L"year", FIELD_INTEGER);
    a.TableNewCol(tbl, 5, L"albumartist", FIELD_STRING);
    a.TableNewCol(tbl, 6, L"ispodcast", FIELD_INTEGER);
    a.TableNewCol(tbl, 7, L"dateremoved", FIELD_DATETIME);
    a.TablePostCols(tbl);

    nde_scanner_t s = a.TableCreateScanner(tbl);
    auto addRow = [&](const wchar_t* fn, const wchar_t* title, const wchar_t* artist,
                      const wchar_t* album, int year, const wchar_t* albumartist) {
        a.ScanNew(s);
        a.ScanSetStr(s, 0, fn);
        a.ScanSetStr(s, 1, title);
        a.ScanSetStr(s, 2, artist);
        a.ScanSetStr(s, 3, album);
        a.ScanSetInt(s, 4, year);
        if (albumartist && albumartist[0]) a.ScanSetStr(s, 5, albumartist);
        a.ScanPost(s);
    };

    // Exact regression case from WACUP ml_ll album art view for single-file FLAC
    addRow(L"C:\\Downloads\\Deep River\\Various - Deep River Of Song  Big Brazos - Texas Prison Recordings, 1933 & 1934.flac",
           L"Black Betty",
           L"James 'Iron Head' Baker & Group",
           L"Deep River Of Song: Big Brazos - Texas Prison Recordings, 1933 & 1934",
           2000, nullptr);
    addRow(L"C:\\Music\\100% Pure [Bonus]\\01 Rock \"N\" Roll.flac",
           L"100% Pure [Bonus]",
           L"Rock \"N\" Roll",
           L"Caf\x00E9 50% [Disc 1]",
           2020, L"Various");
    addRow(L"C:\\Music\\Kino\\01.flac",
           L"\x0413\x0440\x0443\x043F\x043F\x0430 \x043A\x0440\x043E\x0432\x0438",
           L"\x041A\x0438\x043D\x043E",
           L"\x0413\x0440\x0443\x043F\x043F\x0430 \x043A\x0440\x043E\x0432\x0438",
           1988, nullptr);

    // Exact ml_ll.dll Album Art click/double-click query for James 'Iron Head' Baker & Group
    CHECK(CountQueryMatches(a, s,
        L"(dateremoved ISEMPTY)&(((year=2000)&(album=\"Deep River Of Song: Big Brazos - Texas Prison Recordings, 1933 & 1934\")"
        L"&((albumartist=\"James %27Iron Head%27 Baker & Group\")|((albumartist ISEMPTY)&(artist=\"James %27Iron Head%27 Baker & Group\"))))"
        L"|((album ISEMPTY)&(ispodcast=1)&((albumartist=\"Deep River Of Song: Big Brazos - Texas Prison Recordings, 1933 & 1934\")"
        L"|(artist=\"Deep River Of Song: Big Brazos - Texas Prison Recordings, 1933 & 1934\"))))") == 1,
        "ml_ll Album Art query with %27 single quotes matches single FLAC row");

    // Escaped quotes (%22), percent (%25 and %%), brackets (%5B/%5D), and lone literal %
    CHECK(CountQueryMatches(a, s, L"artist=\"Rock %22N%22 Roll\"") == 1, "Query with %22 double quotes");
    CHECK(CountQueryMatches(a, s, L"title=\"100%25 Pure %5BBonus%5D\"") == 1, "Query with %25 and %5B/%5D");
    CHECK(CountQueryMatches(a, s, L"title=\"100%% Pure [Bonus]\"") == 1, "Query with %% double percent");
    CHECK(CountQueryMatches(a, s, L"title=\"100% Pure [Bonus]\"") == 1, "Query with lone literal %");
    CHECK(CountQueryMatches(a, s, L"album=\"Caf%C3%A9 50%25 %5BDisc 1%5D\"") == 1, "Query with UTF-8 %C3%A9");
    CHECK(CountQueryMatches(a, s, L"artist=\"%D0%9A%D0%B8%D0%BD%D0%BE\"") == 1, "Query with UTF-8 Cyrillic %XX");
    CHECK(CountQueryMatches(a, s, L"artist=Rock%20%22N%22%20Roll") == 1, "Bare token with %20 and %22");

    // Unquoted apostrophes inside/leading bare tokens and bare keyword values
    addRow(L"C:\\Music\\OConnor\\01.flac", L"Ain't No Sunshine", L"Sin\x00E9" L"ad O'Connor", L"Doom '93", 1993, nullptr);
    addRow(L"C:\\Music\\Words\\02.flac", L"Rock and Roll", L"Test Band", L"Or Else", 2001, nullptr);
    addRow(L"C:\\Music\\Words\\03.flac", L"Not Like This", L"It Has Begun", L"Never Ends", 2002, nullptr);
    CHECK(CountQueryMatches(a, s, L"artist HAS O'Connor") == 1, "Bare token mid-word apostrophe (O'Connor)");
    CHECK(CountQueryMatches(a, s, L"title HAS Ain't") == 1, "Bare token apostrophe (Ain't)");
    CHECK(CountQueryMatches(a, s, L"album HAS '93") == 1, "Bare token leading apostrophe ('93)");
    CHECK(CountQueryMatches(a, s, L"(album HAS '93) AND (artist HAS O'Connor)") == 1, "Compound bare leading + mid-word apostrophes in parens");
    CHECK(CountQueryMatches(a, s, L"album HAS '93 AND artist HAS O'Connor") == 1, "Compound bare leading + mid-word apostrophes unparenthesized");
    CHECK(CountQueryMatches(a, s, L"artist = 'Sin\x00E9" L"ad O'Connor'") == 1, "Single-quoted literal with internal apostrophe");
    CHECK(CountQueryMatches(a, s, L"title HAS and") == 1, "Bare keyword value after HAS (and)");
    CHECK(CountQueryMatches(a, s, L"(album BEGINS or) AND (year = 2001)") == 1, "Bare keyword value (or) inside parens");
    CHECK(CountQueryMatches(a, s, L"title HAS not") == 1, "Bare keyword value after HAS (not)");
    CHECK(CountQueryMatches(a, s, L"title HAS like") == 1, "Bare keyword value after HAS (like)");
    CHECK(CountQueryMatches(a, s, L"title HAS is") == 1, "Bare keyword value after HAS (is)");
    CHECK(CountQueryMatches(a, s, L"artist HAS has") == 1, "Bare keyword value after HAS (has)");
    CHECK(CountQueryMatches(a, s, L"(title HAS not) | (album HAS ends)") == 1, "Compound bare keyword values (not, ends)");
    // Symbolic operators or missing operands on RHS must still be rejected
    CHECK(a.ScanQuery(s, L"artist = =") == 0, "Reject symbolic RHS (=)");
    CHECK(a.ScanQuery(s, L"artist = !") == 0, "Reject symbolic RHS (!)");
    CHECK(a.ScanQuery(s, L"artist = & title = foo") == 0, "Reject symbolic RHS (&)");
    CHECK(a.ScanQuery(s, L"artist = NOT title = foo") == 0, "Reject missing operand before NOT clause");

    a.TableDestroyScanner(tbl, s);
    a.CloseTableAndDestroy(db, tbl);
    CleanupDbFiles(dat, idx);
}

void TestChunkedStreamingAndLazyFields(const NdeApi& a, const std::wstring& tmp_dir) {
    std::wprintf(L"[Test 8b] Multi-chunk streaming scan, lazy field reads, DeleteAndPost & killswitch...\n");
    std::wstring dat = tmp_dir + L"\\chunk_stream.dat";
    std::wstring idx = tmp_dir + L"\\chunk_stream.idx";
    CleanupDbFiles(dat, idx);

    nde_database_t db = a.CreateDatabase();
    nde_table_t tbl = a.OpenTable(db, dat.c_str(), idx.c_str(), NDE_OPEN_ALWAYS, NDE_CACHE);
    CHECK(tbl != nullptr, "Created chunk_stream table");

    a.TableNewCol(tbl, 0, L"filename", FIELD_FILENAME);
    a.TableNewCol(tbl, 1, L"title", FIELD_STRING);
    a.TableNewCol(tbl, 2, L"rank", FIELD_INTEGER);
    a.TableNewCol(tbl, 3, L"size64", FIELD_INT64);
    a.TablePostCols(tbl);

    constexpr int kTotalRows = 1250; // Spans 3 chunks (512 + 512 + 226)
    nde_scanner_t w = a.TableCreateScanner(tbl);
    for (int i = 1; i <= kTotalRows; ++i) {
        wchar_t fn[64], tt[64];
        swprintf(fn, 64, L"C:\\Stream\\track_%04d.flac", i);
        swprintf(tt, 64, L"Track %d", i);
        a.ScanNew(w);
        a.ScanNewStr(w, 0, fn);
        a.ScanNewStr(w, 1, tt);
        a.ScanNewInt(w, 2, i);
        a.ScanNewInt64(w, 3, 5000000000LL + i);
        a.ScanPost(w);
    }
    a.TableSync(tbl);
    a.TableDestroyScanner(tbl, w);

    // 1. Full forward scan reading only integer/int64 lazily (ml_radio fast path)
    nde_scanner_t s = a.TableCreateScanner(tbl);
    a.ScanFirst(s, nullptr);
    int seen = 0;
    int64_t sum_ranks = 0;
    int64_t last_sz = 0;
    while (!a.ScanEOF(s)) {
        int r = a.ScanGetIntVal(s, 2, -1);
        int64_t sz = a.ScanGetInt64Val(s, 3, -1);
        if (r == seen + 1 && sz == 5000000000LL + r) {
            sum_ranks += r;
            last_sz = sz;
        }
        ++seen;
        a.ScanNext(s, nullptr);
    }
    CHECK(seen == kTotalRows, "Walked all 1250 rows across 3 chunks");
    CHECK(sum_ranks == static_cast<int64_t>(kTotalRows) * (kTotalRows + 1) / 2, "All lazy int/int64 values exact across chunks");
    CHECK(last_sz == 5000000000LL + kTotalRows, "Last row int64 exact");

    // 2. Step backward across chunk boundary (from EOF -> row 1250 -> ... -> row 500)
    a.ScanPrev(s, nullptr);
    CHECK(!a.ScanEOF(s) && a.ScanGetIntVal(s, 2, -1) == kTotalRows, "Previous from EOF lands on last row (1250)");
    int back_ok = 0;
    for (int expect = kTotalRows - 1; expect >= 500; --expect) {
        a.ScanPrev(s, nullptr);
        if (!a.ScanEOF(s) && a.ScanGetIntVal(s, 2, -1) == expect) {
            ++back_ok;
        }
    }
    CHECK(back_ok == (kTotalRows - 500), "Backward navigation across chunk boundary (1250 -> 500) intact");
    const wchar_t* fn500 = a.ScanGetStrVal(s, 0, nullptr);
    CHECK(fn500 && wcscmp(fn500, L"C:\\Stream\\track_0500.flac") == 0, "Lazy string materialization after Previous matches row 500");

    // 3. Edit + DeleteFieldByID + Post on a prefetched row, then verify persistence
    a.ScanEdit(s);
    a.ScanDeleteFieldByID(s, 1); // delete title
    a.ScanSetInt(s, 2, 99999);
    a.ScanPost(s);
    a.TableSync(tbl);

    a.ScanQuery(s, L"rank = 99999");
    a.ScanFirst(s, nullptr);
    CHECK(!a.ScanEOF(s), "Found edited row across chunk cache invalidation");
    CHECK(a.ScanGetStrVal(s, 1, nullptr) == nullptr, "Deleted title stayed NULL after lazy-row Edit+Post");
    CHECK(a.ScanGetInt64Val(s, 3, -1) == 5000000500LL, "Untouched int64 preserved after lazy-row Edit+Post");

    // 4. DeleteAndPost(no_prev=1) right at chunk boundary (row 512) must seamlessly advance to chunk 2 (row 513)
    a.ScanQuery(s, L"");
    a.ScanFirst(s, nullptr);
    int idx_at = 0;
    while (!a.ScanEOF(s) && idx_at < 511) {
        a.ScanNext(s, nullptr);
        ++idx_at;
    }
    CHECK(a.ScanGetIntVal(s, 2, -1) == 512, "Positioned at chunk-1 last row (512)");
    a.ScanDeleteAndPost(s, 1);
    CHECK(!a.ScanEOF(s) && a.ScanGetIntVal(s, 2, -1) == 513, "DeleteAndPost(no_prev=1) at chunk boundary advances to row 513");

    // 5. Killswitch abort mid-scan returns 0 immediately
    int ks = 0;
    a.ScanFirst(s, &ks);
    int ks_steps = 0;
    while (!a.ScanEOF(s)) {
        if (++ks_steps == 600) ks = 1;
        if (!a.ScanNext(s, &ks)) break;
    }
    CHECK(ks_steps == 600, "Killswitch aborted multi-chunk scan at step 600");

    a.TableDestroyScanner(tbl, s);
    a.CloseTableAndDestroy(db, tbl);
    CleanupDbFiles(dat, idx);
}

void TestLegacyV1Migration(const NdeApi& a, const std::wstring& tmp_dir) {
    std::wprintf(L"[Test 9a] Legacy NDE v1 (NDETABLE/NDEINDEX) auto-migration...\n");
    std::wstring dat = tmp_dir + L"\\legacy_v1.dat";
    std::wstring idx = tmp_dir + L"\\legacy_v1.idx";
    CleanupDbFiles(dat, idx);

    CHECK(CreateSyntheticLegacyV1(dat, idx), "Created synthetic NDE v1 files");
    CHECK(FileStartsWith(dat, "NDETABLE", 8), "Source file has NDETABLE header");

    nde_database_t db = a.CreateDatabase();
    nde_table_t tbl = a.OpenTable(db, dat.c_str(), idx.c_str(), NDE_OPEN_ALWAYS, NDE_CACHE);
    CHECK(tbl != nullptr, "OpenTable auto-migrated NDE v1");
    CHECK(a.TableGetCount(tbl) == 3, "Migrated all 3 legacy v1 records");
    CHECK(FileStartsWith(dat, "SQLite format 3\0", 16), "Migrated .dat is now SQLite format 3");
    CHECK(FileStartsWith(dat + L".nde_bak", "NDETABLE", 8), "Original .dat backed up to .nde_bak");

    nde_scanner_t s = a.TableCreateScanner(tbl);
    CHECK(CountQueryMatches(a, s, L"artist = \"Кино\"") == 1, "Queried migrated Cyrillic artist");
    CHECK(a.ScanFirstLocStr(s, 2, FIRST_RECORD, L"Lead Belly", nullptr) == 1, "Located Lead Belly");
    CHECK(a.ScanGetInt64Val(s, 23, 0) == 6000000000LL, "Migrated INT64 > 4GB intact");
    a.TableDestroyScanner(tbl, s);
    a.CloseTableAndDestroy(db, tbl);
    CleanupDbFiles(dat, idx);
}

void TestLegacyV2FixtureMigration(const NdeApi& a, const std::wstring& tmp_dir, const std::wstring& src_dat) {
    std::wprintf(L"[Test 9b] Real WACUP NDETBLv2 migration (%ls)...\n", src_dat.c_str());
    if (!FileStartsWith(src_dat, "NDETBLv2", 8)) {
        std::wprintf(L"  [SKIP] Fixture is not NDETBLv2\n");
        return;
    }
    std::wstring src_idx = src_dat;
    if (src_idx.size() >= 4) {
        src_idx.replace(src_idx.size() - 4, 4, L".idx");
    }

    std::wstring dat = tmp_dir + L"\\legacy_v2.dat";
    std::wstring idx = tmp_dir + L"\\legacy_v2.idx";
    CleanupDbFiles(dat, idx);
    CHECK(CopyFileW(src_dat.c_str(), dat.c_str(), FALSE) != 0, "Copied real NDETBLv2 .dat");
    CHECK(CopyFileW(src_idx.c_str(), idx.c_str(), FALSE) != 0, "Copied real NDEIDXv2 .idx");

    nde_database_t db = a.CreateDatabase();
    nde_table_t tbl = a.OpenTable(db, dat.c_str(), idx.c_str(), NDE_OPEN_ALWAYS, NDE_CACHE);
    CHECK(tbl != nullptr, "OpenTable auto-migrated real NDETBLv2");
    int cnt = a.TableGetCount(tbl);
    std::wprintf(L"  Migrated NDETBLv2 records: %d\n", cnt);
    CHECK(cnt > 0, "Migrated real NDETBLv2 has > 0 records");
    CHECK(FileStartsWith(dat, "SQLite format 3\0", 16), "Converted NDETBLv2 to SQLite format 3");
    CHECK(FileStartsWith(dat + L".nde_bak", "NDETBLv2", 8), "Backed up NDETBLv2 to .nde_bak");

    nde_scanner_t s = a.TableCreateScanner(tbl);
    a.ScanFirst(s, nullptr);
    int walked = 0;
    while (!a.ScanEOF(s)) {
        const wchar_t* fn = a.ScanGetStrVal(s, 0, nullptr);
        if (walked < 3) {
            wchar_t null_def[] = L"(null)";
            std::wprintf(L"    row %d: fn=%ls | title=%ls | artist=%ls\n",
                         walked, fn ? fn : L"(null)",
                         a.ScanGetStrVal(s, 2, null_def),
                         a.ScanGetStrVal(s, 3, null_def));
        }
        ++walked;
        a.ScanNext(s, nullptr);
    }
    CHECK(walked == cnt, "Walked all migrated NDETBLv2 records");
    CHECK(CountQueryMatches(a, s, L"filename ISNOTEMPTY") == cnt, "Query filename ISNOTEMPTY matches all migrated rows");
    a.TableDestroyScanner(tbl, s);
    a.CloseTableAndDestroy(db, tbl);
    CleanupDbFiles(dat, idx);
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    wchar_t exe_path[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
    std::wstring exe_dir = exe_path;
    size_t slash = exe_dir.find_last_of(L"\\/");
    if (slash != std::wstring::npos) exe_dir.resize(slash);

    std::wstring dll_path = (argc >= 2 && argv[1][0]) ? std::wstring(argv[1]) : (exe_dir + L"\\nde.dll");
    std::wprintf(L"Loading %ls (%hs)...\n", dll_path.c_str(),
#ifdef _WIN64
                 "x64"
#else
                 "x86"
#endif
    );

    HMODULE hDll = LoadLibraryW(dll_path.c_str());
    if (!hDll) {
        std::wprintf(L"FATAL: LoadLibraryW failed (err=%lu)\n", GetLastError());
        return 1;
    }

    NdeApi api;
    std::wprintf(L"[Test 0] Verifying all 75 ordinals + 19 named exports...\n");
    if (!LoadAllExports(hDll, api)) {
        std::wprintf(L"FATAL: Missing required exports!\n");
        FreeLibrary(hDll);
        return 1;
    }

    wchar_t tmp_buf[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tmp_buf);
    std::wstring tmp_dir = std::wstring(tmp_buf) + L"wacup_nde_sqlite_test";
    CreateDirectoryW(tmp_dir.c_str(), nullptr);

    TestNdeString(api);
    TestItemRecordW(api);
    TestCoreDatabaseAndQueries(api, tmp_dir);
    TestMemIndexAndMultiHandle(api, tmp_dir);
    TestQueryPercentUnescaping(api, tmp_dir);
    TestChunkedStreamingAndLazyFields(api, tmp_dir);
    TestLegacyV1Migration(api, tmp_dir);
    if (argc >= 3 && argv[2][0]) {
        TestLegacyV2FixtureMigration(api, tmp_dir, argv[2]);
    }

    FreeLibrary(hDll);
    RemoveDirectoryW(tmp_dir.c_str());

    std::wprintf(L"\n=== SUMMARY: %d passed, %d failed ===\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
