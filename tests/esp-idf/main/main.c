/*
 * Links the whole client: an app is initialised and run here only in the sense that the linker
 * must find everything those two calls reach. What the client does on a board is a firmware's -
 * one that supplies its radio and its panel.
 */
#include "mesh/app/app.h"

#include <stdio.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static int (*const volatile init)(struct mesh_app *,
                                  const struct mesh_app_config *) = mesh_app_init;

void app_main(void) {
    for (;;) {
        printf("meshclient esp-idf: linked (%s)\n", init != NULL ? "app" : "none");
        vTaskDelay(pdMS_TO_TICKS(3000));
    }
}
