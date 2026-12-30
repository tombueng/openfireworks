#pragma once
// Bench diagnostics: allocations made while the free heap is low, per task and caller (heapwatch.cpp).
void heapwatch_start(void);
void heapwatch_clear(void);
void heapwatch_print(void);
