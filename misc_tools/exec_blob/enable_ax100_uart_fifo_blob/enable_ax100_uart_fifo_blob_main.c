// This is a blob (executable) that enables the RX/TX FIFO on the AX100 UART (USART2), if it's disabled.
//
// Motivation: The flight firmware's MX_USART2_UART_Init calls HAL_UARTEx_DisableFifoMode by mistake
// (every other UART enables it). Without the FIFO, bytes from the AX100 are dropped/overrun when the
// RX ISR is late, so some uplinked commands arrive with corrupted arguments.
//
// Args Format: none (any args are ignored).
//
// Steps:
// 1. Read USART2 CR1. If FIFOEN is already set, do nothing (NO-OP).
// 2. Otherwise, call HAL_UARTEx_EnableFifoMode (with interrupts disabled, so the RX ISR can't
//    re-arm a reception between its CR1 read and write).
//
// Response Format (JSON):
// {"action":"enable_ax100_uart_fifo_v1","uart_num":2,"success":true,"did_enable":true,"hal_status":0,
//  "before":{"CR1":"0x0000002d","fifo_mode":"0x0"},"after":{"CR1":"0x2000002d","fifo_mode":"0x20000000"}}
//  - success is true if the FIFO is enabled at the end (same as return code 0).
//  - did_enable is false (and hal_status is null) if the FIFO was already enabled.
//  - CR1 bit 29 = FIFOEN. fifo_mode is the HAL handle's FifoMode (0x20000000 = enabled).
//
// Return: 0 if the FIFO is enabled at the end (success), 1 if not.
//
// Usage Example:
// After uplinking the blob as "blobs/enable_ax100_uart_fifo_v1.blob", run:
// CTS1+exec_blob_from_fs(blobs/enable_ax100_uart_fifo_v1.blob,0,0)!


#include <stdint.h>
#include <stdbool.h>

#define USE_HAL_DRIVER 1
#define STM32L4R5xx 1

#include "main.h" // HAL UART + CMSIS headers.

static const char *BLOB_NAME = "enable_ax100_uart_fifo_v1";

extern int snprintf(char *buf, unsigned int size, const char *fmt, ...);

// Resolved against the firmware ELF at link time. HAL_UARTEx_EnableFifoMode is declared by the HAL headers.
extern UART_HandleTypeDef huart2; // AX100 UART (UART_ax100_port_handle).


__attribute__((used, section(".text.entry")))
uint8_t blob_main(
    const char *args_str,
    char *response_buf, unsigned short response_buf_len
) {
    (void)args_str; // Unused arguments.

    const uint32_t cr1_before = huart2.Instance->CR1;
    const uint32_t fifo_mode_before = huart2.FifoMode;
    const bool do_enable = !(cr1_before & USART_CR1_FIFOEN);

    int hal_status = -1; // -1 = not run (printed as null).
    if (do_enable) {
        const uint32_t primask = __get_PRIMASK();
        __disable_irq();
        hal_status = HAL_UARTEx_EnableFifoMode(&huart2);
        __set_PRIMASK(primask);
    }

    const uint32_t cr1_after = huart2.Instance->CR1;
    const bool success = (cr1_after & USART_CR1_FIFOEN) != 0;

    char hal_status_str[5]; // Fits "null".
    if (hal_status < 0) {
        snprintf(hal_status_str, sizeof(hal_status_str), "null");
    }
    else {
        snprintf(hal_status_str, sizeof(hal_status_str), "%d", hal_status);
    }

    snprintf(
        response_buf, response_buf_len,
        "{\"action\":\"%s\",\"uart_num\":2,\"success\":%s,\"did_enable\":%s,\"hal_status\":%s,"
        "\"before\":{\"CR1\":\"0x%08lx\",\"fifo_mode\":\"0x%lx\"},"
        "\"after\":{\"CR1\":\"0x%08lx\",\"fifo_mode\":\"0x%lx\"}}",
        BLOB_NAME, success ? "true" : "false", do_enable ? "true" : "false", hal_status_str,
        cr1_before, fifo_mode_before,
        cr1_after, huart2.FifoMode
    );

    return success ? 0 : 1;
}
