#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

#include "driver/gpio.h"
#include "esp_err.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#define BUTTON_GPIO GPIO_NUM_16
#define BUTTON_PRESSED_LEVEL 0
#define OPEN_LED_GPIO GPIO_NUM_15

#define BUTTON_POLL_PERIOD_MS 10
#define BUTTON_DEBOUNCE_MS 30
#define LONG_PRESS_MS 1000

#define PASSWORD_INPUT_TIMEOUT_MS 3000
#define OPEN_DURATION_MS 5000
#define NO_TIMEOUT_MS 0

#define BUTTON_EVENT_QUEUE_LENGTH 8
#define TASK_STACK_SIZE_BYTES 4096
#define BUTTON_TASK_PRIORITY 4
#define SAFE_LOCK_TASK_PRIORITY 5

static_assert(BUTTON_DEBOUNCE_MS >= 2 * BUTTON_POLL_PERIOD_MS, "debounce window must span at least two polls");
static_assert(BUTTON_POLL_PERIOD_MS * configTICK_RATE_HZ >= 1000, "poll period is shorter than one tick");
static_assert(LONG_PRESS_MS < PASSWORD_INPUT_TIMEOUT_MS, "input timeout must not fire while button is held");
static_assert(LONG_PRESS_MS < OPEN_DURATION_MS, "open duration must outlast a long press");

typedef enum {
    BUTTON_EVENT_PRESS,
    BUTTON_EVENT_SHORT_PRESS,
    BUTTON_EVENT_LONG_PRESS,
    BUTTON_EVENT_COUNT,
} ButtonEvent;

typedef struct {
    bool isRawPressed;
    TickType_t rawChangeTick;
    bool isStablePressed;
    TickType_t pressStartTick;
    bool hasSentLongPress;
} ButtonTracker;

typedef enum {
    SAFE_STATE_LOCKED,
    SAFE_STATE_GOT_FIRST_SHORT,
    SAFE_STATE_GOT_SECOND_SHORT,
    SAFE_STATE_UNLOCKED,
    SAFE_STATE_COUNT,
} SafeState;

typedef enum {
    SAFE_EVENT_PRESS,
    SAFE_EVENT_SHORT_PRESS,
    SAFE_EVENT_LONG_PRESS,
    SAFE_EVENT_TIMEOUT,
    SAFE_EVENT_COUNT,
} SafeEvent;

typedef struct {
    const char *name;
    uint32_t timeoutMs;
    bool isOpenLedOn;
    const char *entryMessage;
} SafeStateDescription;

static const char *MAIN_LOG_TAG = "main";
static const char *BUTTON_LOG_TAG = "button";
static const char *SAFE_LOCK_LOG_TAG = "safe";

static const char *const buttonEventNames[BUTTON_EVENT_COUNT] = {
    [BUTTON_EVENT_PRESS] = "PRESS",
    [BUTTON_EVENT_SHORT_PRESS] = "SHORT",
    [BUTTON_EVENT_LONG_PRESS] = "LONG",
};

static const char *const safeEventNames[SAFE_EVENT_COUNT] = {
    [SAFE_EVENT_PRESS] = "PRESS",
    [SAFE_EVENT_SHORT_PRESS] = "SHORT",
    [SAFE_EVENT_LONG_PRESS] = "LONG",
    [SAFE_EVENT_TIMEOUT] = "TIMEOUT",
};

static const SafeEvent safeEventByButtonEvent[BUTTON_EVENT_COUNT] = {
    [BUTTON_EVENT_PRESS] = SAFE_EVENT_PRESS,
    [BUTTON_EVENT_SHORT_PRESS] = SAFE_EVENT_SHORT_PRESS,
    [BUTTON_EVENT_LONG_PRESS] = SAFE_EVENT_LONG_PRESS,
};

static const SafeStateDescription safeStateDescriptions[SAFE_STATE_COUNT] = {
    [SAFE_STATE_LOCKED] = {
        .name = "LOCKED",
        .timeoutMs = NO_TIMEOUT_MS,
        .isOpenLedOn = false,
        .entryMessage = "safe locked, password: SHORT SHORT LONG",
    },
    [SAFE_STATE_GOT_FIRST_SHORT] = {
        .name = "GOT_FIRST_SHORT",
        .timeoutMs = PASSWORD_INPUT_TIMEOUT_MS,
        .isOpenLedOn = false,
        .entryMessage = "password 1/3 correct",
    },
    [SAFE_STATE_GOT_SECOND_SHORT] = {
        .name = "GOT_SECOND_SHORT",
        .timeoutMs = PASSWORD_INPUT_TIMEOUT_MS,
        .isOpenLedOn = false,
        .entryMessage = "password 2/3 correct",
    },
    [SAFE_STATE_UNLOCKED] = {
        .name = "UNLOCKED",
        .timeoutMs = OPEN_DURATION_MS,
        .isOpenLedOn = true,
        .entryMessage = "ACCESS GRANTED, press the button to lock",
    },
};

static const SafeState safeTransitionTable[SAFE_STATE_COUNT][SAFE_EVENT_COUNT] = {
    [SAFE_STATE_LOCKED] = {
        [SAFE_EVENT_PRESS] = SAFE_STATE_LOCKED,
        [SAFE_EVENT_SHORT_PRESS] = SAFE_STATE_GOT_FIRST_SHORT,
        [SAFE_EVENT_LONG_PRESS] = SAFE_STATE_LOCKED,
        [SAFE_EVENT_TIMEOUT] = SAFE_STATE_LOCKED,
    },
    [SAFE_STATE_GOT_FIRST_SHORT] = {
        [SAFE_EVENT_PRESS] = SAFE_STATE_GOT_FIRST_SHORT,
        [SAFE_EVENT_SHORT_PRESS] = SAFE_STATE_GOT_SECOND_SHORT,
        [SAFE_EVENT_LONG_PRESS] = SAFE_STATE_LOCKED,
        [SAFE_EVENT_TIMEOUT] = SAFE_STATE_LOCKED,
    },
    [SAFE_STATE_GOT_SECOND_SHORT] = {
        [SAFE_EVENT_PRESS] = SAFE_STATE_GOT_SECOND_SHORT,
        [SAFE_EVENT_SHORT_PRESS] = SAFE_STATE_LOCKED,
        [SAFE_EVENT_LONG_PRESS] = SAFE_STATE_UNLOCKED,
        [SAFE_EVENT_TIMEOUT] = SAFE_STATE_LOCKED,
    },
    [SAFE_STATE_UNLOCKED] = {
        [SAFE_EVENT_PRESS] = SAFE_STATE_UNLOCKED,
        [SAFE_EVENT_SHORT_PRESS] = SAFE_STATE_LOCKED,
        [SAFE_EVENT_LONG_PRESS] = SAFE_STATE_LOCKED,
        [SAFE_EVENT_TIMEOUT] = SAFE_STATE_LOCKED,
    },
};

static QueueHandle_t buttonEventQueue;

static void configureButtonPin(void)
{
    const gpio_config_t buttonPinConfiguration = {
        .pin_bit_mask = 1ULL << BUTTON_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&buttonPinConfiguration));
}

static bool readIsButtonPressed(void)
{
    return gpio_get_level(BUTTON_GPIO) == BUTTON_PRESSED_LEVEL;
}

static void sendButtonEvent(ButtonEvent buttonEvent)
{
    if (xQueueSend(buttonEventQueue, &buttonEvent, 0) != pdPASS) {
        ESP_LOGW(BUTTON_LOG_TAG, "event queue is full, %s dropped", buttonEventNames[buttonEvent]);
    }
}

static bool updateStableState(ButtonTracker *tracker, bool isRawPressed, TickType_t currentTick)
{
    if (isRawPressed != tracker->isRawPressed) {
        tracker->isRawPressed = isRawPressed;
        tracker->rawChangeTick = currentTick;
        return false;
    }
    const bool isLevelSettled = (TickType_t)(currentTick - tracker->rawChangeTick) >= pdMS_TO_TICKS(BUTTON_DEBOUNCE_MS);
    if (!isLevelSettled || isRawPressed == tracker->isStablePressed) {
        return false;
    }
    tracker->isStablePressed = isRawPressed;
    return true;
}

static void handlePressStart(ButtonTracker *tracker, TickType_t currentTick)
{
    tracker->pressStartTick = currentTick;
    tracker->hasSentLongPress = false;
    sendButtonEvent(BUTTON_EVENT_PRESS);
}

static void handleRelease(const ButtonTracker *tracker)
{
    if (!tracker->hasSentLongPress) {
        sendButtonEvent(BUTTON_EVENT_SHORT_PRESS);
    }
}

static void handleStableStateChange(ButtonTracker *tracker, TickType_t currentTick)
{
    if (tracker->isStablePressed) {
        handlePressStart(tracker, currentTick);
    } else {
        handleRelease(tracker);
    }
}

static void checkLongPress(ButtonTracker *tracker, TickType_t currentTick)
{
    const bool isHeldLongEnough = (TickType_t)(currentTick - tracker->pressStartTick) >= pdMS_TO_TICKS(LONG_PRESS_MS);
    if (tracker->isStablePressed && !tracker->hasSentLongPress && isHeldLongEnough) {
        tracker->hasSentLongPress = true;
        sendButtonEvent(BUTTON_EVENT_LONG_PRESS);
    }
}

static void buttonTask(void *taskParameter)
{
    (void)taskParameter;
    const bool isPressedAtStart = readIsButtonPressed();
    TickType_t lastWakeTick = xTaskGetTickCount();
    ButtonTracker tracker = {
        .isRawPressed = isPressedAtStart,
        .rawChangeTick = lastWakeTick,
        .isStablePressed = isPressedAtStart,
        .pressStartTick = lastWakeTick,
        .hasSentLongPress = true,
    };

    while (true) {
        xTaskDelayUntil(&lastWakeTick, pdMS_TO_TICKS(BUTTON_POLL_PERIOD_MS));
        const TickType_t currentTick = xTaskGetTickCount();
        if (updateStableState(&tracker, readIsButtonPressed(), currentTick)) {
            handleStableStateChange(&tracker, currentTick);
        }
        checkLongPress(&tracker, currentTick);
    }
}

static void startButtonProducer(void)
{
    configureButtonPin();
    if (xTaskCreate(buttonTask, "button", TASK_STACK_SIZE_BYTES, NULL, BUTTON_TASK_PRIORITY, NULL) != pdPASS) {
        ESP_LOGE(BUTTON_LOG_TAG, "failed to create button task");
        abort();
    }
}

static void configureOpenLedPin(void)
{
    ESP_ERROR_CHECK(gpio_set_level(OPEN_LED_GPIO, 0));
    const gpio_config_t openLedPinConfiguration = {
        .pin_bit_mask = 1ULL << OPEN_LED_GPIO,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&openLedPinConfiguration));
}

static TickType_t convertTimeoutToTicks(uint32_t timeoutMs)
{
    return (timeoutMs == NO_TIMEOUT_MS) ? portMAX_DELAY : pdMS_TO_TICKS(timeoutMs);
}

static SafeEvent waitForSafeEvent(SafeState currentState)
{
    const TickType_t timeoutTicks = convertTimeoutToTicks(safeStateDescriptions[currentState].timeoutMs);
    ButtonEvent buttonEvent;
    if (xQueueReceive(buttonEventQueue, &buttonEvent, timeoutTicks) != pdPASS) {
        return SAFE_EVENT_TIMEOUT;
    }
    return safeEventByButtonEvent[buttonEvent];
}

static void enterSafeState(SafeState safeState)
{
    const SafeStateDescription *stateDescription = &safeStateDescriptions[safeState];
    ESP_ERROR_CHECK(gpio_set_level(OPEN_LED_GPIO, stateDescription->isOpenLedOn ? 1 : 0));
    ESP_LOGI(SAFE_LOCK_LOG_TAG, "%s", stateDescription->entryMessage);
}

static void logSafeTransition(SafeState currentState, SafeEvent safeEvent, SafeState nextState)
{
    ESP_LOGI(SAFE_LOCK_LOG_TAG, "%s --%s--> %s",
             safeStateDescriptions[currentState].name,
             safeEventNames[safeEvent],
             safeStateDescriptions[nextState].name);
}

static void safeLockTask(void *taskParameter)
{
    (void)taskParameter;
    SafeState currentState = SAFE_STATE_LOCKED;
    enterSafeState(currentState);

    while (true) {
        const SafeEvent safeEvent = waitForSafeEvent(currentState);
        const SafeState nextState = safeTransitionTable[currentState][safeEvent];
        logSafeTransition(currentState, safeEvent, nextState);
        if (nextState != currentState) {
            enterSafeState(nextState);
        }
        currentState = nextState;
    }
}

static void startSafeLockConsumer(void)
{
    configureOpenLedPin();
    if (xTaskCreate(safeLockTask, "safe_lock", TASK_STACK_SIZE_BYTES, NULL, SAFE_LOCK_TASK_PRIORITY, NULL) != pdPASS) {
        ESP_LOGE(SAFE_LOCK_LOG_TAG, "failed to create safe lock task");
        abort();
    }
}

static void createButtonEventQueue(void)
{
    buttonEventQueue = xQueueCreate(BUTTON_EVENT_QUEUE_LENGTH, sizeof(ButtonEvent));
    if (buttonEventQueue == NULL) {
        ESP_LOGE(MAIN_LOG_TAG, "failed to create button event queue");
        abort();
    }
}

void app_main(void)
{
    createButtonEventQueue();
    startSafeLockConsumer();
    startButtonProducer();
}
