#include "board.h"
#include "app.h"
#include "FreeRTOS.h"
#include "task.h"

int main(void)
{
    Board_Init();
    App_Start();
    vTaskStartScheduler();
    Board_Fatal("scheduler returned");
    return 0;
}
