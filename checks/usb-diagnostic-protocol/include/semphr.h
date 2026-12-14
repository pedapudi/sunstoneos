/* Model mutex API: declarations only. Each check that links code taking a mutex defines these: a check with one
 * model task as plain flags, a check with threads over its own locks. */
#ifndef MODEL_SEMPHR_H
#define MODEL_SEMPHR_H
#include "FreeRTOS.h"
typedef struct { void *model; } StaticSemaphore_t;
typedef StaticSemaphore_t *SemaphoreHandle_t;
#ifndef pdTRUE
#define pdTRUE ((BaseType_t)1)
#endif
#ifndef portMAX_DELAY
#define portMAX_DELAY ((TickType_t)0xffffffffu)
#endif
SemaphoreHandle_t xSemaphoreCreateMutexStatic(StaticSemaphore_t *);
BaseType_t xSemaphoreTake(SemaphoreHandle_t, TickType_t);
BaseType_t xSemaphoreGive(SemaphoreHandle_t);
#endif
