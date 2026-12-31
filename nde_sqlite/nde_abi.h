#pragma once

#include <windows.h>
#include <cstddef>
#include <cstdint>

namespace nde_sqlite {

// NDE field data types (matches WACUP nde.dll & Winamp NDE SDK)
constexpr uint8_t FIELD_COLUMN     = 0;
constexpr uint8_t FIELD_INDEX      = 1;
constexpr uint8_t FIELD_REDIRECTOR = 2;
constexpr uint8_t FIELD_STRING     = 3;
constexpr uint8_t FIELD_INTEGER    = 4;
constexpr uint8_t FIELD_BOOLEAN    = 5;
constexpr uint8_t FIELD_BINARY     = 6;
constexpr uint8_t FIELD_GUID       = 7;
constexpr uint8_t FIELD_PRIVATE    = 8;
constexpr uint8_t FIELD_BITMAP     = 9;
constexpr uint8_t FIELD_DATETIME   = 10;
constexpr uint8_t FIELD_LENGTH     = 11;
constexpr uint8_t FIELD_FILENAME   = 12;
constexpr uint8_t FIELD_INT64      = 13;
constexpr uint8_t FIELD_UNKNOWN    = 0xFF;

// Locate start marker
constexpr int FIRST_RECORD = -1;

// OpenTable flags (matches Winamp/WACUP NDE)
constexpr int NDE_OPEN_ALWAYS = 1;
constexpr int NDE_CACHE       = 1;

// WACUP itemRecordW struct sizes matching Ord 182 (allocItemRecords) & Ord 183 (freeRecord)
constexpr size_t kItemRecordWSizeX86 = 0x80; // 128 bytes (classic Winamp / WACUP x86)
constexpr size_t kItemRecordWSizeX64 = 0xF0; // 240 bytes (WACUP x64 Build 25892+)

// Opaque handles (also exported to C callers)
struct NdeDatabase;
struct NdeTable;
struct NdeScanner;
struct NdeField;
struct NdeColumnField;
struct NdeFilter;

// Optional debug logger (enabled when WACUP_NDE_LOG=<path> is set in environment)
void NdeDebugLog(const wchar_t* fmt, ...);

// Optional Winamp/WACUP TimeParse output struct used by Ord 147 (NDE_DateTime_Parse)
struct NdeTimeParseOut {
    int32_t offset_used;      // +0x00
    int32_t reserved04;       // +0x04
    int32_t is_relative;      // +0x08
    int32_t relative_type;    // +0x0c
    int32_t year;             // +0x10
    int32_t month;            // +0x14
    int32_t day;              // +0x18
    int32_t hour;             // +0x1c
    int32_t minute;           // +0x20
    int32_t second;           // +0x24
    int32_t weekday;          // +0x28
    int32_t reserved2c;       // +0x2c
    int32_t offset_value;     // +0x30
    int32_t offset_unit;      // +0x34
    int32_t flags;            // +0x38
};

} // namespace nde_sqlite

extern "C" {

typedef void* nde_database_t;
typedef void* nde_table_t;
typedef void* nde_scanner_t;
typedef void* nde_field_t;
typedef void* nde_column_t;
typedef void* nde_filter_t;

typedef void (__cdecl *NDE_WalkFieldsCb)(nde_field_t field, void* user_data);
typedef bool (__cdecl *NDE_WalkFiltersCb)(nde_scanner_t scanner, nde_filter_t filter, void* user_data);
typedef void (__cdecl *NDE_CompactProgressCb)(int pct);

// --- Ordinals 1..9: ndestring reference-counted UTF-16 string pool ---
wchar_t* __cdecl NDE_String_WcsnDup(const wchar_t* src, size_t len);         // @1
uint32_t __cdecl NDE_String_LenChecked(const wchar_t* s);                    // @2
wchar_t* __cdecl NDE_String_Malloc(size_t char_count);                       // @3
void     __cdecl NDE_String_Release(wchar_t* s);                             // @4
wchar_t* __cdecl NDE_String_Retain(wchar_t* s);                              // @5
wchar_t* __cdecl NDE_String_WcsDup(const wchar_t* src);                      // @6
void     __cdecl NDE_String_SetLen(wchar_t* s, uint32_t new_len);            // @7
uint32_t __cdecl NDE_String_Len(const wchar_t* s);                           // @9

// --- Database / Table lifecycle ---
nde_database_t __cdecl NDE_CreateDatabase(void);                             // @86
void           __cdecl NDE_DestroyDatabase(nde_database_t db);               // @89
nde_table_t    __cdecl NDE_Database_OpenTable(nde_database_t db,
                                              const wchar_t* filename,
                                              const wchar_t* indexname,
                                              int create,
                                              int cached);                   // @88
void           __cdecl NDE_Database_CloseTable(nde_database_t db,
                                               nde_table_t table);           // @87
void           __cdecl NDE_Database_CloseTableAndDestroy(nde_database_t db,
                                                         nde_table_t table); // @180

// --- Columns & Indexes ---
unsigned char  __cdecl NDE_ColumnField_GetDataType(nde_column_t col);        // @83
wchar_t*       __cdecl NDE_ColumnField_GetFieldName(nde_column_t col);       // @85
nde_column_t   __cdecl NDE_Table_NewColumnW(nde_table_t table,
                                            unsigned char id,
                                            const wchar_t* name,
                                            unsigned char type);             // @143
void           __cdecl NDE_Table_PostColumns(nde_table_t table);             // @144
int            __cdecl NDE_Table_AddIndexByIDW(nde_table_t table,
                                               unsigned char id,
                                               const wchar_t* name);         // @135
nde_column_t   __cdecl NDE_Table_GetColumnByNameW(nde_table_t table,
                                                  const wchar_t* name);      // @157
void           __cdecl NDE_Table_Sync(nde_table_t table);                    // @146
void           __cdecl NDE_Table_Compact(nde_database_t db,
                                         nde_table_t table,
                                         int* progress);                     // @136
void           __cdecl NDE_Database_CompactEx(nde_database_t db,
                                              nde_table_t table,
                                              int* progress,
                                              NDE_CompactProgressCb cb);     // @172
int            __cdecl NDE_Table_GetRecordsCount(void* table_or_scanner);    // @141 (also @114)
int            __cdecl NDE_Table_GetErrorCount(nde_table_t table);           // @179

// --- Scanners ---
nde_scanner_t  __cdecl NDE_Table_CreateScanner(nde_table_t table);           // @137
nde_scanner_t  __cdecl NDE_Table_CreateScannerEx(nde_table_t table);         // @162
void           __cdecl NDE_Table_DestroyScanner(nde_table_t table,
                                                nde_scanner_t scanner);      // @138
int            __cdecl NDE_Scanner_GetRecordsCount(void* scanner_or_table);  // @114
void           __cdecl NDE_Scanner_First(nde_scanner_t s, int* killswitch);  // @110
int            __cdecl NDE_Scanner_Next(nde_scanner_t s, int* killswitch);   // @125
int            __cdecl NDE_Scanner_Previous(nde_scanner_t s, int* killswitch); // @170
int            __cdecl NDE_Scanner_EOF(nde_scanner_t s);                     // @108
void           __cdecl NDE_Scanner_New(nde_scanner_t s);                     // @121
void           __cdecl NDE_Scanner_Edit(nde_scanner_t s);                    // @109
void           __cdecl NDE_Scanner_Post(nde_scanner_t s);                    // @126
void           __cdecl NDE_Scanner_Delete(nde_scanner_t s);                  // @106
void           __cdecl NDE_Scanner_DeleteAndPost(nde_scanner_t s,
                                                 unsigned char no_prev);     // @171
int            __cdecl NDE_Scanner_Query(nde_scanner_t s,
                                         const wchar_t* query);              // @127
unsigned char  __cdecl NDE_Scanner_QueryAndFirst(nde_scanner_t s,
                                                 const wchar_t* query,
                                                 int* killswitch);           // @175
int            __cdecl NDE_Scanner_LocateFilename(nde_scanner_t s,
                                                  unsigned char id,
                                                  int from,
                                                  wchar_t* filename,
                                                  int* ns);                  // @116
int            __cdecl NDE_Scanner_LocateInteger(nde_scanner_t s,
                                                 unsigned char id,
                                                 int from,
                                                 int value,
                                                 int* ns);                   // @117
unsigned char  __cdecl NDE_Scanner_FirstAndLocateString(nde_scanner_t s,
                                                        unsigned char id,
                                                        int from,
                                                        const wchar_t* str,
                                                        int* ns);            // @173
unsigned char  __cdecl NDE_Scanner_FirstAndLocateFilename(nde_scanner_t s,
                                                          unsigned char id,
                                                          int from,
                                                          const wchar_t* str,
                                                          unsigned char is_nde,
                                                          int* ns);          // @174
float          __cdecl NDE_Scanner_Fragmentation(nde_scanner_t s);           // @158

// --- Fields & Fast Field Accessors ---
unsigned char  __cdecl NDE_Field_GetID(nde_field_t f);                       // @90
unsigned char  __cdecl NDE_Field_GetType(nde_field_t f);                     // @91
nde_field_t    __cdecl NDE_Scanner_GetFieldByID(nde_scanner_t s,
                                                unsigned char id);           // @111
nde_field_t    __cdecl NDE_Scanner_NewFieldByID(nde_scanner_t s,
                                                unsigned char id);           // @122
void           __cdecl NDE_Scanner_DeleteField(nde_scanner_t s,
                                               nde_field_t f);               // @107
void           __cdecl NDE_Scanner_DeleteFieldByID(nde_scanner_t s,
                                                   unsigned char id);        // @169
void           __cdecl NDE_Scanner_WalkFields(nde_scanner_t s,
                                              NDE_WalkFieldsCb cb,
                                              void* user_data);              // @130
void           __cdecl NDE_Scanner_WalkFilters(nde_scanner_t s,
                                               NDE_WalkFiltersCb cb,
                                               void* user_data);             // @161

wchar_t*       __cdecl NDE_StringField_GetString(nde_field_t f);             // @131
void           __cdecl NDE_StringField_SetNDEString(nde_field_t f,
                                                    wchar_t* ndestr);        // @132
void           __cdecl NDE_StringField_SetString(nde_field_t f,
                                                 const wchar_t* str);        // @133
int            __cdecl NDE_IntegerField_GetValue(nde_field_t f);             // @101
void           __cdecl NDE_IntegerField_SetValue(nde_field_t f, int val);    // @102
int64_t        __cdecl NDE_Int64Field_GetValue(nde_field_t f);               // @98
void           __cdecl NDE_Int64Field_SetValue(nde_field_t f, int64_t val);  // @99

void           __cdecl NDE_Scanner_NewStringFieldByID(nde_scanner_t s,
                                                      unsigned char id,
                                                      const wchar_t* val);   // @163
void           __cdecl NDE_Scanner_NewIntFieldByID(nde_scanner_t s,
                                                   unsigned char id,
                                                   int val);                 // @164
void           __cdecl NDE_Scanner_NewInt64FieldByID(nde_scanner_t s,
                                                     unsigned char id,
                                                     int64_t val);           // @165
void           __cdecl NDE_Scanner_SetStringValueByID(nde_scanner_t s,
                                                      unsigned char id,
                                                      const wchar_t* val);   // @166
void           __cdecl NDE_Scanner_SetIntValueByID(nde_scanner_t s,
                                                   unsigned char id,
                                                   int val);                 // @167
void           __cdecl NDE_Scanner_SetInt64ValueByID(nde_scanner_t s,
                                                     unsigned char id,
                                                     int64_t val);           // @168
void           __cdecl NDE_Scanner_SetNDEStringValueByID(nde_scanner_t s,
                                                         unsigned char id,
                                                         wchar_t* ndestr);   // @184
wchar_t*       __cdecl NDE_Scanner_GetStringValueByID(nde_scanner_t s,
                                                      unsigned char id,
                                                      wchar_t* def_val);     // @176
int            __cdecl NDE_Scanner_GetIntValueByID(nde_scanner_t s,
                                                   unsigned char id,
                                                   int def_val);             // @177
int64_t        __cdecl NDE_Scanner_GetInt64ValueByID(nde_scanner_t s,
                                                     unsigned char id,
                                                     int64_t def_val);       // @178

// --- DateTime & itemRecordW WACUP Helpers ---
int64_t        __cdecl NDE_DateTime_Parse(int64_t base_time,
                                          const wchar_t* expr,
                                          void* out_timeparse);              // @147
const wchar_t* __cdecl NDE_SetRecordExtendedItem(void* item_rec,
                                                 const wchar_t* name,
                                                 const wchar_t* value,
                                                 int len,
                                                 unsigned char release_src,
                                                 unsigned char retain_src);  // @181
void*          __cdecl NDE_AllocItemRecords(size_t count);                   // @182
void           __cdecl NDE_FreeItemRecord(void* item_rec);                   // @183

// --- Internal / rarely-used WACUP utility ordinals ---
int            __cdecl NDE_CompatStub185(void* a, void* b, void* c, int d);  // @185
void*          __cdecl NDE_CompatStub186(void* a, void* b, void* c);         // @186

} // extern "C"
