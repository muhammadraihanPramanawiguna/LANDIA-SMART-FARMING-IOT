
#include "offline_storage.h"

#include <Arduino.h>
#include <LittleFS.h>
#include <esp_system.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

// ============================================================
// LITTLEFS RECOVERY CONFIGURATION
// ============================================================

// 1 = Format LittleFS jika mount gagal (RECOVERY SEMENTARA)
// 0 = Mode normal, tidak melakukan format otomatis
//
// PENTING:
// Setelah recovery berhasil, ubah menjadi 0 dan upload ulang.

#define LITTLEFS_RECOVERY_FORMAT 0
// ============================================================
// LANDIA FARM - OFFLINE STORAGE V3
//
// Strategy:
// - Append-only saat enqueue.
// - Checksum untuk validasi integritas record.
// - Recovery untuk menangani interrupted write.
// - Compaction hanya ketika record mendapat ACK.
// - Telemetry dan event memiliki akses antrean terpisah.
// - Tidak melakukan format LittleFS otomatis.
// ============================================================

namespace {

// ------------------------------------------------------------
// FILE PATHS
// ------------------------------------------------------------

const char* EVENT_FILE = "/offline_events.log";
const char* TELEMETRY_FILE = "/offline_telemetry.log";

const char* EVENT_TEMP = "/offline_events.tmp";
const char* TELEMETRY_TEMP = "/offline_telemetry.tmp";

const char* EVENT_BACKUP = "/offline_events.bak";
const char* TELEMETRY_BACKUP = "/offline_telemetry.bak";

// ------------------------------------------------------------
// STORAGE LIMITS
// ------------------------------------------------------------

const size_t MAX_STORAGE_PERCENT = 70;
const size_t EVENT_RESERVE_PERCENT = 15;

const size_t MAX_TOPIC_LENGTH = 128;
const size_t MAX_PAYLOAD_LENGTH = 512;
const size_t MAX_RECORD_ID_LENGTH = 40;

// ID + topic + payload + checksum + separator.
const size_t MAX_LINE_LENGTH =
    MAX_RECORD_ID_LENGTH +
    MAX_TOPIC_LENGTH +
    MAX_PAYLOAD_LENGTH +
    32;

bool storageReady = false;

// ------------------------------------------------------------
// INTERNAL ENUMS
// ------------------------------------------------------------

enum class LineResult {
    NONE,
    COMPLETE,
    UNTERMINATED,
    TOO_LONG
};

enum class SearchResult {
    FOUND,
    NOT_FOUND,
    ERROR
};

// ------------------------------------------------------------
// FILE PATH HELPERS
// ------------------------------------------------------------

const char* queuePath(bool isEvent) {
    return isEvent ? EVENT_FILE : TELEMETRY_FILE;
}

const char* tempPath(bool isEvent) {
    return isEvent ? EVENT_TEMP : TELEMETRY_TEMP;
}

const char* backupPath(bool isEvent) {
    return isEvent ? EVENT_BACKUP : TELEMETRY_BACKUP;
}

const char* queueName(bool isEvent) {
    return isEvent ? "EVENT" : "TELEMETRY";
}

// ------------------------------------------------------------
// RECORD ID GENERATION
// ------------------------------------------------------------

bool generateRecordId(String& recordId) {
    uint32_t randomA = esp_random();
    uint32_t randomB = esp_random();

    char buffer[MAX_RECORD_ID_LENGTH + 1];

    int length = snprintf(
        buffer,
        sizeof(buffer),
        "LND-%08lX%08lX",
        (unsigned long)randomA,
        (unsigned long)randomB
    );

    if (length <= 0 ||
        length >= (int)sizeof(buffer)) {
        return false;
    }

    recordId = buffer;

    return true;
}

// ------------------------------------------------------------
// INPUT VALIDATION
// ------------------------------------------------------------

bool containsInvalidCharacter(const char* value) {
    if (value == nullptr) {
        return true;
    }

    return strchr(value, '\t') != nullptr ||
           strchr(value, '\n') != nullptr ||
           strchr(value, '\r') != nullptr;
}

bool isValidRecord(const OfflineRecord& record) {
    if (record.recordId.length() == 0 ||
        record.recordId.length() > MAX_RECORD_ID_LENGTH ||
        record.topic.length() == 0 ||
        record.topic.length() > MAX_TOPIC_LENGTH ||
        record.payload.length() == 0 ||
        record.payload.length() > MAX_PAYLOAD_LENGTH) {
        return false;
    }

    if (containsInvalidCharacter(record.recordId.c_str()) ||
        containsInvalidCharacter(record.topic.c_str()) ||
        containsInvalidCharacter(record.payload.c_str())) {
        return false;
    }

    return true;
}

// ------------------------------------------------------------
// CHECKSUM - FNV-1a 32 BIT
// ------------------------------------------------------------

uint32_t calculateChecksum(
    bool isEvent,
    const String& recordId,
    const String& topic,
    const String& payload
) {
    uint32_t hash = 2166136261UL;

    auto update = [&hash](const String& value) {
        for (size_t i = 0; i < value.length(); ++i) {
            hash ^= (uint8_t)value[i];
            hash *= 16777619UL;
        }
    };

    hash ^= isEvent ? 'E' : 'T';
    hash *= 16777619UL;

    update(recordId);
    update(topic);
    update(payload);

    return hash;
}

// ------------------------------------------------------------
// RECORD SERIALIZATION
//
// V3:
// E<TAB>ID<TAB>topic<TAB>payload<TAB>checksum<NEWLINE>
// T<TAB>ID<TAB>topic<TAB>payload<TAB>checksum<NEWLINE>
// ------------------------------------------------------------

String makeRecord(const OfflineRecord& record) {
    uint32_t checksum = calculateChecksum(
        record.isEvent,
        record.recordId,
        record.topic,
        record.payload
    );

    char checksumBuffer[9];

    snprintf(
        checksumBuffer,
        sizeof(checksumBuffer),
        "%08lX",
        (unsigned long)checksum
    );

    String serialized;

    serialized.reserve(
        record.recordId.length() +
        record.topic.length() +
        record.payload.length() +
        32
    );

    serialized += record.isEvent ? "E\t" : "T\t";
    serialized += record.recordId;
    serialized += '\t';
    serialized += record.topic;
    serialized += '\t';
    serialized += record.payload;
    serialized += '\t';
    serialized += checksumBuffer;
    serialized += '\n';

    return serialized;
}

// ------------------------------------------------------------
// LEGACY RECORD PARSER
// ------------------------------------------------------------

bool parseLegacyRecord(
    const String& line,
    bool isEvent,
    OfflineRecord& record
) {
    int first = line.indexOf('\t');
    int second = line.indexOf('\t', first + 1);
    int third = line.indexOf('\t', second + 1);

    if (first < 0 || second < 0 || third < 0) {
        return false;
    }

    record.recordId = line.substring(0, first);
    record.topic = line.substring(first + 1, second);
    record.payload = line.substring(second + 1, third);
    record.isEvent = isEvent;

    return isValidRecord(record);
}

// ------------------------------------------------------------
// RECORD PARSER
// ------------------------------------------------------------

bool parseRecord(
    const String& line,
    bool expectedEvent,
    OfflineRecord& record,
    bool& legacy
) {
    legacy = false;

    if (line.length() == 0 ||
        line.length() > MAX_LINE_LENGTH) {
        return false;
    }

    // V3 record harus diawali E atau T.
    if (line[0] != 'E' &&
        line[0] != 'T') {

        legacy = true;

        return parseLegacyRecord(
            line,
            expectedEvent,
            record
        );
    }

    bool isEvent = line[0] == 'E';

    if (isEvent != expectedEvent ||
        line.length() < 3 ||
        line[1] != '\t') {
        return false;
    }

    int first = line.indexOf('\t', 2);
    int second = line.indexOf('\t', first + 1);
    int third = line.indexOf('\t', second + 1);

    if (first < 0 || second < 0 || third < 0) {
        return false;
    }

    record.recordId = line.substring(2, first);
    record.topic = line.substring(first + 1, second);
    record.payload = line.substring(second + 1, third);
    record.isEvent = isEvent;

    String checksumText = line.substring(third + 1);

    if (checksumText.length() != 8) {
        return false;
    }

    if (!isValidRecord(record)) {
        return false;
    }

    char* endPointer = nullptr;

    unsigned long storedChecksum = strtoul(
        checksumText.c_str(),
        &endPointer,
        16
    );

    if (endPointer == checksumText.c_str() ||
        *endPointer != '\0') {
        return false;
    }

    uint32_t calculatedChecksum = calculateChecksum(
        record.isEvent,
        record.recordId,
        record.topic,
        record.payload
    );

    return calculatedChecksum ==
           (uint32_t)storedChecksum;
}

// ------------------------------------------------------------
// LINE READER
// ------------------------------------------------------------

LineResult readLine(File& file, String& line) {
    line = "";

    bool foundData = false;

    while (file.available()) {
        int value = file.read();

        if (value < 0) {
            break;
        }

        foundData = true;

        if (value == '\n') {
            return LineResult::COMPLETE;
        }

        if (line.length() >= MAX_LINE_LENGTH) {
            return LineResult::TOO_LONG;
        }

        if (value != '\r') {
            line += (char)value;
        }
    }

    if (!foundData) {
        return LineResult::NONE;
    }

    return LineResult::UNTERMINATED;
}

// ------------------------------------------------------------
// APPEND RECORD
// ------------------------------------------------------------

bool appendRecord(
    const char* path,
    const String& serialized
) {
    File file = LittleFS.open(path, "a");

    if (!file) {
        Serial.printf(
            "[OFFLINE] ERROR: gagal membuka file append: %s\n",
            path
        );
        return false;
    }

    size_t expected = serialized.length();
    size_t written = file.print(serialized);

    file.flush();
    file.close();

    if (written != expected) {
        Serial.printf(
            "[OFFLINE] ERROR: append tidak lengkap (%u/%u bytes) pada %s.\n",
            (unsigned int)written,
            (unsigned int)expected,
            path
        );
        return false;
    }

    return true;
}

// ------------------------------------------------------------
// QUEUE SIZE
// ------------------------------------------------------------

size_t queueSize(const char* path) {
    if (!LittleFS.exists(path)) {
        return 0;
    }

    File file = LittleFS.open(path, "r");

    if (!file) {
        return 0;
    }

    size_t result = file.size();

    file.close();

    return result;
}

// ------------------------------------------------------------
// FIND RECORD
// ------------------------------------------------------------

SearchResult findRecord(
    bool isEvent,
    const String& targetId
) {
    const char* path = queuePath(isEvent);

    if (!LittleFS.exists(path)) {
        return SearchResult::NOT_FOUND;
    }

    File file = LittleFS.open(path, "r");

    if (!file) {
        return SearchResult::ERROR;
    }

    SearchResult result = SearchResult::NOT_FOUND;

    String line;

    while (true) {
        LineResult lineResult = readLine(file, line);

        if (lineResult == LineResult::NONE) {
            break;
        }

        if (lineResult == LineResult::TOO_LONG) {
            result = SearchResult::ERROR;
            break;
        }

        OfflineRecord record;
        bool legacy = false;

        if (!parseRecord(
                line,
                isEvent,
                record,
                legacy
            )) {
            result = SearchResult::ERROR;
            break;
        }

        if (record.recordId == targetId) {
            if (result == SearchResult::FOUND) {
                result = SearchResult::ERROR;
                break;
            }

            result = SearchResult::FOUND;
        }

        if (lineResult == LineResult::UNTERMINATED) {
            break;
        }
    }

    file.close();

    return result;
}

// ------------------------------------------------------------
// QUEUE COMPACTION
// ------------------------------------------------------------

bool compactQueue(
    bool isEvent,
    const String& targetId
) {
    const char* path = queuePath(isEvent);
    const char* temp = tempPath(isEvent);
    const char* backup = backupPath(isEvent);

    File source = LittleFS.open(path, "r");

    if (!source) {
        return false;
    }

    File destination = LittleFS.open(temp, "w");

    if (!destination) {
        source.close();
        return false;
    }

    bool success = true;
    size_t removedCount = 0;

    String line;

    while (true) {
        LineResult lineResult = readLine(source, line);

        if (lineResult == LineResult::NONE) {
            break;
        }

        if (lineResult == LineResult::TOO_LONG) {
            success = false;
            break;
        }

        OfflineRecord record;
        bool legacy = false;

        if (!parseRecord(
                line,
                isEvent,
                record,
                legacy
            )) {
            success = false;
            break;
        }

        if (record.recordId == targetId) {
            ++removedCount;
        } else {
            String serialized = makeRecord(record);

            if (destination.print(serialized) !=
                serialized.length()) {
                success = false;
                break;
            }
        }

        if (lineResult == LineResult::UNTERMINATED) {
            break;
        }
    }

    source.close();

    destination.flush();
    destination.close();

    if (!success || removedCount != 1) {
        LittleFS.remove(temp);

        Serial.println(
            "[OFFLINE] ERROR: compaction gagal atau ID ambigu."
        );

        return false;
    }

    if (LittleFS.exists(backup) &&
        !LittleFS.remove(backup)) {
        LittleFS.remove(temp);
        return false;
    }

    if (!LittleFS.rename(path, backup)) {
        LittleFS.remove(temp);
        return false;
    }

    if (!LittleFS.rename(temp, path)) {
        LittleFS.rename(backup, path);

        Serial.println(
            "[OFFLINE] ERROR: aktivasi file hasil compaction gagal."
        );

        return false;
    }

    if (LittleFS.exists(backup) &&
        !LittleFS.remove(backup)) {
        Serial.println(
            "[OFFLINE] WARNING: backup lama belum terhapus."
        );
    }

    return true;
}

// ------------------------------------------------------------
// VALIDATE QUEUE FILE
// ------------------------------------------------------------

// Digunakan saat recovery untuk memastikan file aktif/backup
// benar-benar dapat dibaca sebelum file backup dihapus.
bool validateQueueFile(const char* path, bool isEvent) {

    if (!LittleFS.exists(path)) {
        return false;
    }

    File file = LittleFS.open(path, "r");

    if (!file) {
        return false;
    }

    bool valid = true;
    String line;

    while (true) {
        LineResult result = readLine(file, line);

        if (result == LineResult::NONE) {
            break;
        }

        if (result == LineResult::TOO_LONG) {
            valid = false;
            break;
        }

        OfflineRecord record;
        bool legacy = false;

        if (!parseRecord(line, isEvent, record, legacy)) {
            valid = false;
            break;
        }

        // Record terakhir tanpa newline tetap boleh dipulihkan,
        // selama isi record dan checksum-nya valid.
        if (result == LineResult::UNTERMINATED) {
            break;
        }
    }

    file.close();
    return valid;
}

// ------------------------------------------------------------
// QUEUE RECOVERY
// ------------------------------------------------------------

bool recoverQueueFiles(bool isEvent) {
    Serial.printf("[OFFLINE] Recovery %s dimulai.\n", queueName(isEvent));

    const char* path = queuePath(isEvent);
    const char* temp = tempPath(isEvent);
    const char* backup = backupPath(isEvent);

    const bool pathExists = LittleFS.exists(path);
    const bool backupExists = LittleFS.exists(backup);

    if (!pathExists && backupExists) {

        // Jangan restore backup yang checksum/format-nya rusak.
        if (!validateQueueFile(backup, isEvent)) {
            Serial.println(
                "[OFFLINE] ERROR: backup antrean tidak valid; file dipertahankan."
            );
            return false;
        }

        if (!LittleFS.rename(backup, path)) {
            Serial.println(
                "[OFFLINE] ERROR: gagal memulihkan backup."
            );
            return false;
        }

    } else if (pathExists && backupExists) {

        // Jangan hapus backup sebelum memastikan file aktif valid.
        if (validateQueueFile(path, isEvent)) {

            if (!LittleFS.remove(backup)) {
                Serial.println(
                    "[OFFLINE] WARNING: backup lama belum terhapus."
                );
            }

        } else if (validateQueueFile(backup, isEvent)) {

            Serial.println(
                "[OFFLINE] WARNING: file aktif rusak; memulihkan backup."
            );

            if (!LittleFS.remove(path)) {
                Serial.println(
                    "[OFFLINE] ERROR: file aktif rusak tidak dapat dipindahkan."
                );
                return false;
            }

            if (!LittleFS.rename(backup, path)) {
                Serial.println(
                    "[OFFLINE] ERROR: backup valid gagal dipulihkan."
                );
                return false;
            }

        } else {

            // Kedua salinan dipertahankan untuk investigasi manual.
            Serial.println(
                "[OFFLINE] ERROR: file aktif dan backup sama-sama tidak valid."
            );
            return false;
        }

    }
    // Jika hanya file aktif yang tersedia, biarkan proses recovery
    // di bawah menangani legacy record atau interrupted append terakhir.

    // TEMP bukan sumber data utama. Setelah path/backup dipilih,
    // temp yang tersisa dari proses terputus boleh dibuang.
    if (LittleFS.exists(temp)) {
        if (!LittleFS.remove(temp)) {
            Serial.println(
                "[OFFLINE] ERROR: temporary file tidak dapat dihapus."
            );
            return false;
        }
    }

    if (!LittleFS.exists(path)) {
        return true;
    }

    File source = LittleFS.open(path, "r");

    if (!source) {
        Serial.printf("[OFFLINE] ERROR: recovery %s gagal membuka %s.\n", queueName(isEvent), path);
        return false;
    }

    bool needsRewrite = false;
    bool success = true;

    String line;

    while (true) {
        LineResult lineResult = readLine(source, line);

        if (lineResult == LineResult::NONE) {
            break;
        }

        if (lineResult == LineResult::TOO_LONG) {
            success = false;
            break;
        }

        OfflineRecord record;
        bool legacy = false;

        if (!parseRecord(
                line,
                isEvent,
                record,
                legacy
            )) {
            if (lineResult == LineResult::UNTERMINATED) {
                needsRewrite = true;
                break;
            }

            success = false;
            break;
        }

        if (legacy ||
            lineResult == LineResult::UNTERMINATED) {
            needsRewrite = true;
        }

        if (lineResult == LineResult::UNTERMINATED) {
            break;
        }
    }

    source.close();

    if (!success) {
        Serial.printf(
            "[OFFLINE] ERROR: recovery %s menemukan record rusak/terlalu panjang; file asli dipertahankan.\n",
            queueName(isEvent)
        );
        return false;
    }

    if (!needsRewrite) {
        Serial.printf("[OFFLINE] Recovery %s OK (tidak perlu rewrite).\n", queueName(isEvent));
        return true;
    }

    source = LittleFS.open(path, "r");

    if (!source) {
        return false;
    }

    File destination = LittleFS.open(temp, "w");

    if (!destination) {
        source.close();
        return false;
    }

    success = true;

    while (true) {
        LineResult lineResult = readLine(source, line);

        if (lineResult == LineResult::NONE) {
            break;
        }

        if (lineResult == LineResult::TOO_LONG) {
            success = false;
            break;
        }

        OfflineRecord record;
        bool legacy = false;

        if (!parseRecord(
                line,
                isEvent,
                record,
                legacy
            )) {
            if (lineResult == LineResult::UNTERMINATED) {
                break;
            }

            success = false;
            break;
        }

        String serialized = makeRecord(record);

        if (destination.print(serialized) !=
            serialized.length()) {
            success = false;
            break;
        }

        if (lineResult == LineResult::UNTERMINATED) {
            break;
        }
    }

    source.close();

    destination.flush();
    destination.close();

    if (!success) {
        LittleFS.remove(temp);

        Serial.println(
            "[OFFLINE] ERROR: migrasi antrean gagal."
        );

        return false;
    }

    if (LittleFS.exists(backup)) {
        if (!LittleFS.remove(backup)) {
            LittleFS.remove(temp);
            return false;
        }
    }

    if (!LittleFS.rename(path, backup)) {
        LittleFS.remove(temp);
        return false;
    }

    if (!LittleFS.rename(temp, path)) {
        LittleFS.rename(backup, path);

        Serial.println(
            "[OFFLINE] ERROR: aktivasi hasil recovery gagal."
        );

        return false;
    }

    if (LittleFS.exists(backup) &&
        !LittleFS.remove(backup)) {
        Serial.println(
            "[OFFLINE] WARNING: backup recovery belum terhapus."
        );
    }

    return true;
}

// ------------------------------------------------------------
// READ FIRST RECORD
// ------------------------------------------------------------

bool readFirstRecord(
    bool isEvent,
    OfflineRecord& record
) {
    const char* path = queuePath(isEvent);

    if (!LittleFS.exists(path)) {
        return false;
    }

    File file = LittleFS.open(path, "r");

    if (!file) {
        Serial.println(
            "[OFFLINE] ERROR: gagal membuka antrean."
        );

        return false;
    }

    String line;

    LineResult result = readLine(file, line);

    file.close();

    if (result == LineResult::NONE) {
        return false;
    }

    if (result == LineResult::TOO_LONG) {
        Serial.println(
            "[OFFLINE] ERROR: record pertama terlalu panjang."
        );

        return false;
    }

    bool legacy = false;

    if (!parseRecord(
            line,
            isEvent,
            record,
            legacy
        )) {
        Serial.println(
            "[OFFLINE] ERROR: record pertama tidak valid."
        );

        return false;
    }

    return true;
}

// ------------------------------------------------------------
// COUNT RECORDS
// ------------------------------------------------------------

size_t countRecords(const char* path) {
    if (!LittleFS.exists(path)) {
        return 0;
    }

    File file = LittleFS.open(path, "r");

    if (!file) {
        return 0;
    }

    size_t count = 0;
    String line;

    while (true) {
        LineResult result = readLine(file, line);

        if (result == LineResult::NONE ||
            result == LineResult::TOO_LONG) {
            break;
        }

        ++count;

        if (result == LineResult::UNTERMINATED) {
            break;
        }
    }

    file.close();

    return count;
}

} // namespace

// ============================================================
// PUBLIC API
// ============================================================

// ------------------------------------------------------------
// STORAGE STATUS
// ------------------------------------------------------------

bool offlineStorageIsReady() {
    return storageReady;
}

// ------------------------------------------------------------
// INITIALIZATION
// ------------------------------------------------------------

// ------------------------------------------------------------
// INITIALIZATION
// ------------------------------------------------------------

bool offlineStorageBegin() {
    storageReady = false;

    Serial.println();
    Serial.println("========== OFFLINE STORAGE INIT ==========");

    // --------------------------------------------------------
    // STEP 1: MOUNT LITTLEFS
    // --------------------------------------------------------

    Serial.println("[OFFLINE] Step 1/3: mount LittleFS...");

    if (!LittleFS.begin(false)) {

        Serial.println("[OFFLINE] ERROR: mount LittleFS gagal.");

#if LITTLEFS_RECOVERY_FORMAT == 1

        // ----------------------------------------------------
        // TEMPORARY RECOVERY MODE
        // ----------------------------------------------------

        Serial.println("[OFFLINE] RECOVERY MODE AKTIF.");
        Serial.println("[OFFLINE] Data LittleFS lama akan dihapus.");
        Serial.println("[OFFLINE] Melakukan format LittleFS...");

        if (!LittleFS.format()) {
            Serial.println("[OFFLINE] ERROR: format LittleFS gagal!");
            Serial.println("[OFFLINE] Storage tetap disabled.");
            return false;
        }

        Serial.println("[OFFLINE] Format LittleFS berhasil.");
        Serial.println("[OFFLINE] Mount ulang LittleFS...");

        if (!LittleFS.begin(false)) {
            Serial.println("[OFFLINE] ERROR: mount setelah format gagal!");
            Serial.println("[OFFLINE] Storage tetap disabled.");
            return false;
        }

        Serial.println("[OFFLINE] Recovery LittleFS berhasil.");

#else

        // ----------------------------------------------------
        // NORMAL MODE
        // ----------------------------------------------------

        Serial.println("[OFFLINE] Recovery format tidak aktif.");
        Serial.println("[OFFLINE] Offline Storage disabled.");
        return false;

#endif
    }

    // --------------------------------------------------------
    // LITTLEFS MOUNTED
    // --------------------------------------------------------

    Serial.printf(
        "[OFFLINE] LittleFS mounted. Total=%u bytes, Used=%u bytes, Free=%u bytes.\n",
        (unsigned int)LittleFS.totalBytes(),
        (unsigned int)LittleFS.usedBytes(),
        (unsigned int)(
            LittleFS.totalBytes() - LittleFS.usedBytes()
        )
    );

    // --------------------------------------------------------
    // STEP 2: RECOVERY EVENT QUEUE
    // --------------------------------------------------------

    Serial.println("[OFFLINE] Step 2/3: recovery EVENT queue...");

    if (!recoverQueueFiles(true)) {
        Serial.println(
            "[OFFLINE] ERROR: recovery EVENT gagal. Storage belum READY."
        );

        LittleFS.end();
        return false;
    }

    // --------------------------------------------------------
    // STEP 3: RECOVERY TELEMETRY QUEUE
    // --------------------------------------------------------

    Serial.println("[OFFLINE] Step 3/3: recovery TELEMETRY queue...");

    if (!recoverQueueFiles(false)) {
        Serial.println(
            "[OFFLINE] ERROR: recovery TELEMETRY gagal. Storage belum READY."
        );

        LittleFS.end();
        return false;
    }

    // --------------------------------------------------------
    // STORAGE READY
    // --------------------------------------------------------

    storageReady = true;

    Serial.printf(
        "[OFFLINE] Event records: %u\n",
        (unsigned int)offlineStorageEventCount()
    );

    Serial.printf(
        "[OFFLINE] Telemetry records: %u\n",
        (unsigned int)offlineStorageTelemetryCount()
    );

    Serial.println("[OFFLINE] LittleFS READY. Offline queue aktif.");

    return true;
}

// ------------------------------------------------------------
// GENERATE RECORD ID
// ------------------------------------------------------------

bool offlineStorageGenerateRecordId(
    char* buffer,
    size_t bufferSize
) {
    if (!storageReady ||
        buffer == nullptr ||
        bufferSize < MAX_RECORD_ID_LENGTH + 1) {
        return false;
    }

    String recordId;

    if (!generateRecordId(recordId)) {
        return false;
    }

    if (recordId.length() + 1 > bufferSize) {
        return false;
    }

    recordId.toCharArray(buffer, bufferSize);

    return true;
}

// ------------------------------------------------------------
// ENQUEUE WITH EXPLICIT RECORD ID
// ------------------------------------------------------------

bool offlineStorageEnqueue(
    const char* recordId,
    const char* topic,
    const char* payload,
    bool isEvent
) {
    if (!storageReady ||
        recordId == nullptr ||
        topic == nullptr ||
        payload == nullptr ||
        recordId[0] == '\0' ||
        topic[0] == '\0' ||
        payload[0] == '\0') {
        return false;
    }

    if (containsInvalidCharacter(recordId) ||
        containsInvalidCharacter(topic) ||
        containsInvalidCharacter(payload)) {
        Serial.println(
            "[OFFLINE] ERROR: karakter pemisah tidak valid."
        );

        return false;
    }

    if (strlen(recordId) > MAX_RECORD_ID_LENGTH ||
        strlen(topic) > MAX_TOPIC_LENGTH ||
        strlen(payload) > MAX_PAYLOAD_LENGTH) {
        Serial.println(
            "[OFFLINE] ERROR: ukuran record melewati batas."
        );

        return false;
    }

    OfflineRecord record;

    record.recordId = recordId;
    record.topic = topic;
    record.payload = payload;
    record.isEvent = isEvent;

    if (!isValidRecord(record)) {
        Serial.println(
            "[OFFLINE] ERROR: record tidak valid."
        );

        return false;
    }

    // Pastikan ID tidak digunakan oleh record lain.
    SearchResult eventResult = findRecord(
        true,
        record.recordId
    );

    if (eventResult != SearchResult::NOT_FOUND) {
        Serial.println(
            "[OFFLINE] ERROR: recordId sudah ada atau antrean event bermasalah."
        );

        return false;
    }

    SearchResult telemetryResult = findRecord(
        false,
        record.recordId
    );

    if (telemetryResult != SearchResult::NOT_FOUND) {
        Serial.println(
            "[OFFLINE] ERROR: recordId sudah ada atau antrean telemetry bermasalah."
        );

        return false;
    }

    size_t total = LittleFS.totalBytes();
    size_t used = LittleFS.usedBytes();

    if (total == 0) {
        return false;
    }

    const size_t overallLimit =
        total * MAX_STORAGE_PERCENT / 100;

    const size_t eventReserve =
        total * EVENT_RESERVE_PERCENT / 100;

    const size_t telemetryLimit =
        overallLimit - eventReserve;

    String serialized = makeRecord(record);

    if (used + serialized.length() > overallLimit) {
        Serial.println(
            "[OFFLINE] ERROR: batas penggunaan LittleFS tercapai."
        );

        return false;
    }

    size_t currentQueueBytes =
        queueSize(queuePath(isEvent));

    if (isEvent) {
        if (currentQueueBytes + serialized.length() >
            eventReserve) {
            Serial.println(
                "[OFFLINE] ERROR: cadangan antrean event penuh."
            );

            return false;
        }
    } else {
        if (used + serialized.length() > telemetryLimit) {
            Serial.println(
                "[OFFLINE] ERROR: batas antrean telemetry tercapai."
            );

            return false;
        }
    }

    // Compaction membuat salinan sementara sebelum file lama diganti.
    // Sisakan ruang minimal sebesar antrean terbesar + margin agar
    // ACK/remove tidak gagal hanya karena LittleFS kehabisan ruang.
    const size_t telemetryBytes = queueSize(TELEMETRY_FILE);
    const size_t eventBytes = queueSize(EVENT_FILE);

    const size_t projectedTelemetry =
        telemetryBytes + (isEvent ? 0 : serialized.length());

    const size_t projectedEvents =
        eventBytes + (isEvent ? serialized.length() : 0);

    const size_t projectedUsed = used + serialized.length();
    const size_t projectedFree =
        (projectedUsed <= total) ? (total - projectedUsed) : 0;

    const size_t largestQueue =
        (projectedTelemetry > projectedEvents)
            ? projectedTelemetry
            : projectedEvents;

    const size_t compactionMargin =
        (total / 20 > 1024) ? (total / 20) : 1024;

    if (projectedFree < largestQueue + compactionMargin) {
        Serial.println(
            "[OFFLINE] ERROR: ruang cadangan compaction tidak mencukupi."
        );
        return false;
    }

    // Append-only: tidak menulis ulang seluruh antrean.
    if (!appendRecord(
            queuePath(isEvent),
            serialized
        )) {
        return false;
    }

    Serial.printf(
        "[OFFLINE] Enqueued %s: %s\n",
        isEvent ? "EVENT" : "TELEMETRY",
        record.recordId.c_str()
    );

    return true;
}

// ------------------------------------------------------------
// LEGACY ENQUEUE
//
// Dipertahankan untuk kompatibilitas pemanggil lama.
// Integrasi MQTT berikutnya harus menggunakan overload
// dengan recordId eksplisit.
// ------------------------------------------------------------

bool offlineStorageEnqueue(
    const char* topic,
    const char* payload,
    bool isEvent
) {
    char recordId[MAX_RECORD_ID_LENGTH + 1];

    if (!offlineStorageGenerateRecordId(
            recordId,
            sizeof(recordId)
        )) {
        return false;
    }

    return offlineStorageEnqueue(
        recordId,
        topic,
        payload,
        isEvent
    );
}

// ------------------------------------------------------------
// PEEK TELEMETRY QUEUE
// ------------------------------------------------------------

bool offlineStoragePeekTelemetry(OfflineRecord& record) {
    if (!storageReady) {
        Serial.println(
            "[OFFLINE] Storage belum siap untuk telemetry."
        );
        return false;
    }

    if (!readFirstRecord(false, record)) {
        return false;
    }

    if (record.isEvent) {
        Serial.println(
            "[OFFLINE] ERROR: telemetry queue berisi event."
        );
        return false;
    }

    return true;
}

// ------------------------------------------------------------
// PEEK EVENT QUEUE
// ------------------------------------------------------------

bool offlineStoragePeekEvent(OfflineRecord& record) {
    if (!storageReady) {
        Serial.println(
            "[OFFLINE] Storage belum siap untuk event."
        );
        return false;
    }

    if (!readFirstRecord(true, record)) {
        return false;
    }

    if (!record.isEvent) {
        Serial.println(
            "[OFFLINE] ERROR: event queue berisi telemetry."
        );
        return false;
    }

    return true;
}

// ------------------------------------------------------------
// LEGACY PEEK
// ------------------------------------------------------------
// Dipertahankan untuk kompatibilitas pemanggil lama.
// Perilaku lama: event diprioritaskan.
// MQTT manager baru harus memakai peek terpisah.
// ------------------------------------------------------------

bool offlineStoragePeek(OfflineRecord& record) {
    if (!storageReady) {
        return false;
    }

    if (offlineStoragePeekEvent(record)) {
        return true;
    }

    // Jangan melewati event pertama jika antrean event
    // memiliki data tetapi record pertamanya tidak dapat dibaca.
    if (LittleFS.exists(EVENT_FILE) &&
        queueSize(EVENT_FILE) > 0) {
        Serial.println(
            "[OFFLINE] Event queue bermasalah. "
            "Telemetry tidak diprioritaskan oleh legacy peek."
        );
        return false;
    }

    return offlineStoragePeekTelemetry(record);
}

// ------------------------------------------------------------
// REMOVE BY ACKNOWLEDGED RECORD ID
// ------------------------------------------------------------

bool offlineStorageRemove(const char* recordId) {
    if (!storageReady ||
        recordId == nullptr ||
        recordId[0] == '\0' ||
        strlen(recordId) > MAX_RECORD_ID_LENGTH ||
        containsInvalidCharacter(recordId)) {
        return false;
    }

    String targetId = recordId;

    SearchResult eventResult = findRecord(
        true,
        targetId
    );

    if (eventResult == SearchResult::ERROR) {
        Serial.println(
            "[OFFLINE] ERROR: antrean event tidak dapat diverifikasi."
        );

        return false;
    }

    if (eventResult == SearchResult::FOUND) {
        if (!compactQueue(true, targetId)) {
            return false;
        }

        Serial.printf(
            "[OFFLINE] Event ACK removed: %s\n",
            recordId
        );

        return true;
    }

    SearchResult telemetryResult = findRecord(
        false,
        targetId
    );

    if (telemetryResult == SearchResult::ERROR) {
        Serial.println(
            "[OFFLINE] ERROR: antrean telemetry tidak dapat diverifikasi."
        );

        return false;
    }

    if (telemetryResult == SearchResult::FOUND) {
        if (!compactQueue(false, targetId)) {
            return false;
        }

        Serial.printf(
            "[OFFLINE] Telemetry ACK removed: %s\n",
            recordId
        );

        return true;
    }

    Serial.printf(
        "[OFFLINE] WARNING: record ID tidak ditemukan: %s\n",
        recordId
    );

    return false;
}

// ------------------------------------------------------------
// QUEUE STATISTICS
// ------------------------------------------------------------

size_t offlineStorageTelemetryCount() {
    if (!storageReady) {
        return 0;
    }

    return countRecords(TELEMETRY_FILE);
}

size_t offlineStorageEventCount() {
    if (!storageReady) {
        return 0;
    }

    return countRecords(EVENT_FILE);
}
