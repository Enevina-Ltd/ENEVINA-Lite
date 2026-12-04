#pragma once
// 30-day history (15-minute records) and event log: PSRAM ring, LittleFS
// persistence on the otherwise unused "spiffs" partition, quarter-hour
// flushes, GET /api/history. See cottage/history_store.hpp for the rules.
#include "cottage/history_store.hpp"
#include "cottage/model_checkpoint.hpp"
#include "cottage/learning_trace.hpp"
#include "cottage/ota_image_staging.hpp"
class CottageWebServer;

namespace enevina_firmware {
// Once in setup(): allocates the ring in PSRAM, mounts the history partition
// (formats ONLY that partition if it has never been formatted) and loads what
// was saved. If anything fails the history keeps working in RAM only and the
// API says so; no other storage (NVS, OTA, settings) is touched.
void history_initialize();
// Flush and freeze the recorder only for final activation.
bool history_flush_for_ota();
void history_resume_after_ota();
// OTA staging uses only its own LittleFS file and the existing history guard.
// No filesystem formatting, history eviction, or app-slot write occurs.
bool history_ota_spool_prepare(const enevina::cottage::ota::SpoolIdentity& id);
bool history_ota_spool_read(const enevina::cottage::ota::SpoolIdentity& id,uint32_t offset,uint8_t* data);
bool history_ota_spool_store(const enevina::cottage::ota::SpoolIdentity& id,uint32_t offset,const uint8_t* data);
void history_ota_spool_discard();
// Every ~15 s from one worker task.
void history_observe(const enevina::cottage::HistoryInputs& inputs);
void history_http(CottageWebServer& web);
// Optional bounded exact training evidence; storage failure never prevents
// learning, ordinary history, heat control or an authorized OTA.
bool history_learning_trace_append(const enevina::cottage::LearningTraceRecord& record);
void history_learning_trace_http(CottageWebServer& web);
bool history_learning_trace_snapshot(enevina::cottage::LearningTraceRecord* out,
                                     size_t cap,size_t& used);
// Newest event of a kind (persisted across reboots): utc and its 32-bit arg.
// Nonblocking optional lookup: false also means the history store is busy.
bool history_last_event(uint8_t kind,uint32_t& utc,uint32_t& arg);
uint32_t history_read_busy_count();
// Separate fixed/variable model files on the already mounted LittleFS.
// A failed mount/lock/read is not evidence that a checkpoint is absent.
enevina::cottage::CheckpointRead history_model_read(bool variable,uint8_t* data,size_t cap,size_t& used);
bool history_model_write(bool variable,const uint8_t* data,size_t used);
enevina::cottage::CheckpointRead history_validation_read(bool variable,unsigned slot,uint8_t* data,size_t cap,size_t& used);
bool history_validation_write(bool variable,unsigned slot,const uint8_t* data,size_t used);
enevina::cottage::CheckpointRead history_authority_read(bool variable,uint8_t* data,size_t cap,size_t& used);
bool history_authority_write(bool variable,const uint8_t* data,size_t used);
bool history_authority_present(bool variable);
bool history_model_erase(bool variable);
bool history_model_present(bool variable); // true also when absence cannot be verified
// Completed maintenance observations, same atomic file/lock as model storage.
// The fixed-model reset also erases this file or advances its bound epoch.
enevina::cottage::CheckpointRead history_maintenance_read(uint8_t* data,size_t cap,size_t& used);
bool history_maintenance_write(const uint8_t* data,size_t used);
enevina::cottage::CheckpointRead history_maintenance_trials_read(uint8_t* data,size_t cap,size_t& used);
bool history_maintenance_trials_write(const uint8_t* data,size_t used);
enevina::cottage::CheckpointRead history_baseload_read(uint8_t* data,size_t cap,size_t& used);
bool history_baseload_write(const uint8_t* data,size_t used);
bool history_maintenance_present(); // true if absence cannot be verified
}
