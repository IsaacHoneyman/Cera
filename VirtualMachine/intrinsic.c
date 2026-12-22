#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <time.h>
#include "intrinsic.h"
#include "memory.h"
#include "logger.h"
#include <stdatomic.h>
#include <unistd.h>
#include "multithreading.h"

static CeraValue string_to_list(CeraValue val)
{
    if (val.tag != VAL_STRING)
        return val;

    ObjString *str = (ObjString *)val.as.obj;
    CeraValue list;
    list.tag = VAL_LIST;
    list.as.obj = NULL;
    CeraValue *tail = &list;

    uint32_t size;
    for (uint32_t i = 0; i < str->length; i += size)
    {
        ObjList *node = (ObjList *)allocateObject(sizeof(ObjList), VAL_LIST);
        node->head.tag = VAL_CHAR;
        node->head.as.int_val = utf8_decode(str->chars + i, str->length - i, &size);
        node->tail.tag = VAL_LIST;
        node->tail.as.obj = NULL;

        tail->as.obj = (Obj *)node;
        tail = &node->tail;
    }

    release(val);
    return list;
}

// Reads until EOF (or newline if by_line), NULL on failure
static char *read_stream(FILE *file, bool by_line, size_t *length)
{
    size_t capacity = 1024;
    char *buffer = malloc(capacity);
    *length = 0;

    while (buffer != NULL)
    {
        if (by_line)
        {
            int c = fgetc(file);
            if (c == EOF || c == '\n')
                break;
            buffer[(*length)++] = (char)c;
        }
        else
        {
            size_t bytes_read = fread(buffer + *length, 1, capacity - *length, file);
            if (bytes_read == 0)
                break;
            *length += bytes_read;
        }

        if (*length == capacity)
        {
            capacity *= 2;
            char *bigger = realloc(buffer, capacity);
            if (bigger == NULL)
                free(buffer);
            buffer = bigger;
        }
    }

    if (ferror(file))
    {
        clearerr(file);
        free(buffer);
        return NULL;
    }
    return buffer;
}

// --- Threading Helpers ---

static int reserve_threads(int64_t requested, int len)
{
    if (requested > max_system_threads)
    {
        log_warning("Requested %" PRId64 " threads exceeds logical hardware limit (%d). Clamping allocation to prevent CPU thrashing.",
                    requested, max_system_threads);
    }

    int wanted = (requested < len) ? (int)requested : len;
    int active = atomic_load(&global_active_threads);
    int granted;
    do
    {
        granted = (active + wanted > max_system_threads) ? max_system_threads - active : wanted;
        if (granted <= 1)
            return 1; // run on the current thread
    } while (!atomic_compare_exchange_weak(&global_active_threads, &active, active + granted));

    return granted;
}

static void free_threads(int num_threads)
{
    if (num_threads > 1)
        atomic_fetch_sub(&global_active_threads, num_threads);
}

// Returns false if the work was done on this thread instead
static bool spawn_worker(pthread_t *thread, void *(*worker)(void *), void *state, int num_threads)
{
    if (num_threads > 1 && pthread_create(thread, NULL, worker, state) == 0)
        return true;

    ThreadArena *arena = current_arena;
    worker(state);
    current_arena = arena;
    return false;
}

static void free_arena(ThreadArena *arena)
{
    free(arena->base);
    free(arena);
}

int execute_intrinsic(VM *vm, uint8_t intrinsic_id)
{
    switch (intrinsic_id)
    {
    case INTR_ARR_LENGTH:
    {
        CeraValue arr_val = pop(vm);
        ObjArray *arr = (ObjArray *)arr_val.as.obj;

        CeraValue res;
        res.tag = VAL_INT;
        res.as.int_val = arr->length;

        release(arr_val);
        push(vm, res);
        return 0;
    }

    case INTR_GET:
    {
        CeraValue index_val = pop(vm);
        CeraValue arr_val = pop(vm);
        ObjArray *arr = (ObjArray *)arr_val.as.obj;
        int64_t idx = index_val.as.int_val;

        CeraValue payload;
        bool is_some = (idx >= 0 && idx < arr->length);

        if (is_some)
        {
            payload = arr->elements[idx];
            retain(payload);
        }
        else
        {
            payload.tag = VAL_UNIT;
            payload.as.int_val = 0;
        }

        ObjADT *adt = newOption(is_some, payload);
        release(arr_val);

        CeraValue res;
        res.tag = VAL_ADT;
        res.as.obj = (Obj *)adt;
        push(vm, res);
        return 0;
    }

    case INTR_ARR_CONCAT:
    {
        CeraValue right_val = pop(vm);
        CeraValue left_val = pop(vm);

        ObjArray *left = (ObjArray *)left_val.as.obj;
        ObjArray *right = (ObjArray *)right_val.as.obj;

        ObjArray *new_arr = newArray(left->length + right->length);

        for (int i = 0; i < left->length; i++)
        {
            new_arr->elements[i] = left->elements[i];
            retain(new_arr->elements[i]);
        }
        for (int i = 0; i < right->length; i++)
        {
            new_arr->elements[left->length + i] = right->elements[i];
            retain(new_arr->elements[left->length + i]);
        }

        release(left_val);
        release(right_val);

        CeraValue res;
        res.tag = VAL_ARRAY;
        res.as.obj = (Obj *)new_arr;

        push(vm, res);
        return 0;
    }

    case INTR_OUT:
    {
        CeraValue arg = pop(vm);

        uint32_t length;
        char *text = flatten_char_list(arg, &length);
        fwrite(text, 1, length, stdout);

        free(text);
        release(arg);

        CeraValue res;
        res.tag = VAL_UNIT;
        res.as.int_val = 0;
        push(vm, res);
        return 0;
    }

    case INTR_IN:
    {
        size_t length;
        char *buffer = read_stream(stdin, true, &length);

        CeraValue result;
        result.tag = VAL_STRING;
        result.as.obj = (Obj *)newStringOfLength(buffer, (buffer != NULL) ? length : 0);
        free(buffer);

        push(vm, result);
        return 0;
    }

    case INTR_ARR_TO_LIST:
    {
        CeraValue arr_val = pop(vm);
        ObjArray *arr = (ObjArray *)arr_val.as.obj;

        CeraValue current_tail;
        current_tail.tag = VAL_LIST;
        current_tail.as.obj = NULL;

        for (int i = arr->length - 1; i >= 0; i--)
        {
            // Using correct managed allocator abstraction
            ObjList *node = (ObjList *)allocateObject(sizeof(ObjList), VAL_LIST);

            CeraValue elem = arr->elements[i];
            retain(elem);

            node->head = elem;
            node->tail = current_tail;

            current_tail.tag = VAL_LIST;
            current_tail.as.obj = (Obj *)node;
        }

        release(arr_val);
        push(vm, current_tail);
        return 0;
    }

    case INTR_LIST_TO_ARR:
    {
        CeraValue lst_val = string_to_list(pop(vm));

        int len = 0;
        ObjList *curr = (ObjList *)lst_val.as.obj;
        while (curr != NULL)
        {
            len++;
            if (curr->tail.tag != VAL_LIST)
                break;
            curr = (ObjList *)curr->tail.as.obj;
        }

        ObjArray *new_arr = newArray(len);
        curr = (ObjList *)lst_val.as.obj;

        for (int i = 0; i < len; i++)
        {
            if (curr == NULL)
                break;

            new_arr->elements[i] = curr->head;
            retain(curr->head);

            if (curr->tail.tag != VAL_LIST)
                break;
            curr = (ObjList *)curr->tail.as.obj;
        }

        release(lst_val);

        CeraValue res;
        res.tag = VAL_ARRAY;
        res.as.obj = (Obj *)new_arr;

        push(vm, res);
        return 0;
    }

    case INTR_INT_TO_FLOAT:
    {
        CeraValue arg = pop(vm);
        CeraValue result;
        result.tag = VAL_FLOAT;
        result.as.float_val = (double)arg.as.int_val;
        push(vm, result);
        return 0;
    }

    case INTR_FLOAT_TO_INT:
    {
        CeraValue arg = pop(vm);
        CeraValue result;
        result.tag = VAL_INT;
        result.as.int_val = (int64_t)arg.as.float_val;
        push(vm, result);
        return 0;
    }

    case INTR_CHAR_TO_INT:
    case INTR_INT_TO_CHAR:
    {
        CeraValue arg = pop(vm);
        CeraValue result;
        // CHAR and INT structurally share the same underlying memory mapping
        result.tag = (intrinsic_id == INTR_CHAR_TO_INT) ? VAL_INT : VAL_CHAR;
        result.as.int_val = arg.as.int_val;
        push(vm, result);
        return 0;
    }

    case INTR_INT_TO_CHARS:
    {
        CeraValue arg = pop(vm);
        char buffer[64];
        snprintf(buffer, sizeof(buffer), "%" PRId64, arg.as.int_val);

        CeraValue result;
        result.tag = VAL_STRING;
        result.as.obj = (Obj *)newString(buffer);

        push(vm, result);
        return 0;
    }

    case INTR_BOOL_TO_CHARS:
    {
        CeraValue arg = pop(vm);
        const char *text = arg.as.int_val ? "true" : "false";

        CeraValue result;
        result.tag = VAL_STRING;
        result.as.obj = (Obj *)newString(text);

        push(vm, result);
        return 0;
    }

    case INTR_FLOAT_TO_CHARS:
    {
        CeraValue arg = pop(vm);

        char buffer[64];
        snprintf(buffer, sizeof(buffer), "%g", arg.as.float_val);

        CeraValue result;
        result.tag = VAL_STRING;
        result.as.obj = (Obj *)newString(buffer);

        push(vm, result);
        return 0;
    }

    case INTR_CHARS_TO_INT:
    {
        CeraValue arg = pop(vm);
        char *str = flatten_char_list(arg, NULL);

        char *endptr;
        errno = 0;
        int64_t parsed_val = strtoll(str, &endptr, 10);
        bool has_number = (endptr != str && errno != ERANGE);
        while (*endptr != '\0' && isspace((unsigned char)*endptr))
        {
            endptr++;
        }

        CeraValue payload;
        bool is_some = (has_number && *endptr == '\0');

        if (is_some)
        {
            payload.tag = VAL_INT;
            payload.as.int_val = parsed_val;
        }
        else
        {
            payload.tag = VAL_UNIT;
            payload.as.int_val = 0;
        }

        ObjADT *adt = newOption(is_some, payload);

        free(str);
        release(arg);

        CeraValue result;
        result.tag = VAL_ADT;
        result.as.obj = (Obj *)adt;
        push(vm, result);
        return 0;
    }

    case INTR_CHARS_TO_FLOAT:
    {
        CeraValue arg = pop(vm);
        char *str = flatten_char_list(arg, NULL);

        char *endptr;
        double parsed_val = strtod(str, &endptr);
        bool has_number = (endptr != str);
        while (*endptr != '\0' && isspace((unsigned char)*endptr))
        {
            endptr++;
        }

        CeraValue payload;
        bool is_some = (has_number && *endptr == '\0');

        if (is_some)
        {
            payload.tag = VAL_FLOAT;
            payload.as.float_val = parsed_val;
        }
        else
        {
            payload.tag = VAL_UNIT;
            payload.as.int_val = 0;
        }

        ObjADT *adt = newOption(is_some, payload);

        free(str);
        release(arg);

        CeraValue result;
        result.tag = VAL_ADT;
        result.as.obj = (Obj *)adt;
        push(vm, result);
        return 0;
    }

    case INTR_CONCAT:
    {
        CeraValue right = pop(vm);
        CeraValue left = pop(vm);

        bool left_is_str = (left.tag == VAL_STRING);
        bool right_is_str = (right.tag == VAL_STRING);

        if (left_is_str || right_is_str)
        {
            uint32_t len1, len2;
            char *s1 = flatten_char_list(left, &len1);
            char *s2 = flatten_char_list(right, &len2);

            s1 = realloc(s1, len1 + len2 + 1);
            memcpy(s1 + len1, s2, len2);

            ObjString *new_str = newStringOfLength(s1, len1 + len2);

            free(s1);
            free(s2);
            release(left);
            release(right);

            CeraValue res;
            res.tag = VAL_STRING;
            res.as.obj = (Obj *)new_str;
            push(vm, res);
            return 0;
        }

        // Standard Generic List Concatenation Path
        if (left.tag == VAL_LIST && right.tag == VAL_LIST)
        {
            if (left.as.obj == NULL)
            {
                release(left);
                push(vm, right);
                return 0;
            }

            int left_len = 0;
            ObjList *curr = (ObjList *)left.as.obj;
            while (curr != NULL)
            {
                left_len++;
                if (curr->tail.tag != VAL_LIST)
                    break;
                curr = (ObjList *)curr->tail.as.obj;
            }

            CeraValue *temp_buffer = malloc(sizeof(CeraValue) * left_len);
            curr = (ObjList *)left.as.obj;
            for (int i = 0; i < left_len; i++)
            {
                if (curr == NULL)
                    break;
                temp_buffer[i] = curr->head;
                if (curr->tail.tag != VAL_LIST)
                    break;
                curr = (ObjList *)curr->tail.as.obj;
            }

            CeraValue current_tail = right;
            retain(current_tail);

            for (int i = left_len - 1; i >= 0; i--)
            {
                ObjList *node = (ObjList *)allocateObject(sizeof(ObjList), VAL_LIST);

                CeraValue head_val = temp_buffer[i];
                retain(head_val);

                node->head = head_val;
                node->tail = current_tail;

                current_tail.tag = VAL_LIST;
                current_tail.as.obj = (Obj *)node;
            }

            free(temp_buffer);
            release(left);
            release(right);

            push(vm, current_tail);
            return 0;
        }

        return 1;
    }

    case INTR_RAND:
    {
        CeraValue result;
        result.tag = VAL_FLOAT;
        result.as.float_val = (double)rand() / (double)RAND_MAX;
        push(vm, result);
        return 0;
    }

    case INTR_RAND_INT:
    {
        CeraValue result;
        result.tag = VAL_INT;

        // rand() only guarantees 15 random bits
        uint64_t bits = 0;
        for (int i = 0; i < 5; i++)
            bits = (bits << 15) ^ (uint64_t)(rand() & 0x7FFF);

        result.as.int_val = (int64_t)bits;
        push(vm, result);
        return 0;
    }

    case INTR_SQRT:
    {
        CeraValue arg = pop(vm);

        CeraValue result;
        result.tag = VAL_FLOAT;
        result.as.float_val = sqrt(arg.as.float_val);
        push(vm, result);
        return 0;
    }

    case INTR_READ:
    {
        CeraValue path_val = pop(vm);
        char *path = flatten_char_list(path_val, NULL);
        FILE *file = fopen(path, "rb");

        CeraValue payload;
        bool is_ok = false;

        size_t size;
        char *content = (file != NULL) ? read_stream(file, false, &size) : NULL;
        if (file != NULL)
            fclose(file);

        if (content == NULL)
        {
            char err_buf[256];
            snprintf(err_buf, sizeof(err_buf), "File could not be opened: %s", path);
            payload.tag = VAL_STRING;
            payload.as.obj = (Obj *)newString(err_buf);
        }
        else
        {
            is_ok = true;
            payload.tag = VAL_STRING;
            payload.as.obj = (Obj *)newStringOfLength(content, size);
            free(content);
        }

        ObjADT *result_adt = newResult(is_ok, payload);
        free(path);
        release(path_val);

        CeraValue final_result;
        final_result.tag = VAL_ADT;
        final_result.as.obj = (Obj *)result_adt;
        push(vm, final_result);
        return 0;
    }

    case INTR_WRITE:
    case INTR_APPEND:
    {
        CeraValue content = pop(vm);
        CeraValue path = pop(vm);

        uint32_t length;
        char *file_path = flatten_char_list(path, NULL);
        char *file_data = flatten_char_list(content, &length);

        const char *mode = (intrinsic_id == INTR_WRITE) ? "w" : "a";
        FILE *f = fopen(file_path, mode);

        CeraValue payload;
        bool is_ok = false;

        bool written = (f != NULL && fwrite(file_data, 1, length, f) == length);
        if (f != NULL && fclose(f) != 0)
            written = false;

        if (!written)
        {
            payload.tag = VAL_STRING;
            payload.as.obj = (Obj *)newString((intrinsic_id == INTR_WRITE)
                                                  ? "Failed to write to file"
                                                  : "Failed to append to file");
        }
        else
        {
            is_ok = true;
            payload.tag = VAL_UNIT;
            payload.as.int_val = 0;
        }

        ObjADT *adt = newResult(is_ok, payload);

        free(file_path);
        free(file_data);
        release(path);
        release(content);

        CeraValue res;
        res.tag = VAL_ADT;
        res.as.obj = (Obj *)adt;
        push(vm, res);
        return 0;
    }

    case INTR_TIME:
    {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        CeraValue res;
        res.tag = VAL_INT;
        res.as.int_val = ((int64_t)ts.tv_sec * 1000LL) + ((int64_t)ts.tv_nsec / 1000000LL);
        push(vm, res);
        return 0;
    }

    case INTR_TIME_LOCAL:
    {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        struct tm local_tm;
        localtime_r(&ts.tv_sec, &local_tm);
        char z_buf[8];
        strftime(z_buf, sizeof(z_buf), "%z", &local_tm);
        long offset = 0;
        if (strlen(z_buf) >= 5)
        {
            int hours = (z_buf[1] - '0') * 10 + (z_buf[2] - '0');
            int mins = (z_buf[3] - '0') * 10 + (z_buf[4] - '0');
            offset = (hours * 3600) + (mins * 60);
            if (z_buf[0] == '-')
            {
                offset = -offset;
            }
        }
        int64_t local_sec = (int64_t)ts.tv_sec + offset;

        CeraValue res;
        res.tag = VAL_INT;
        res.as.int_val = (local_sec * 1000LL) + ((int64_t)ts.tv_nsec / 1000000LL);
        push(vm, res);
        return 0;
    }

    case INTR_UPTIME:
    {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        CeraValue res;
        res.tag = VAL_INT;
        res.as.int_val = ((int64_t)ts.tv_sec * 1000LL) + ((int64_t)ts.tv_nsec / 1000000LL);
        push(vm, res);
        return 0;
    }

    case INTR_READ_BIN:
    {
        CeraValue path_val = pop(vm);
        char *path = flatten_char_list(path_val, NULL);
        FILE *file = fopen(path, "rb");

        CeraValue payload;
        bool is_ok = false;

        size_t size;
        uint8_t *buffer = (file != NULL) ? (uint8_t *)read_stream(file, false, &size) : NULL;
        if (file != NULL)
            fclose(file);

        if (buffer == NULL)
        {
            payload.tag = VAL_STRING;
            payload.as.obj = (Obj *)newString("Failed to open binary file");
        }
        else
        {
            ObjArray *arr = newArray((int)size);
            for (size_t i = 0; i < size; i++)
            {
                CeraValue byte_val;
                byte_val.tag = VAL_INT;
                byte_val.as.int_val = buffer[i];
                arr->elements[i] = byte_val;
            }
            free(buffer);

            is_ok = true;
            payload.tag = VAL_ARRAY;
            payload.as.obj = (Obj *)arr;
        }

        ObjADT *result_adt = newResult(is_ok, payload);
        free(path);
        release(path_val);

        CeraValue final_result;
        final_result.tag = VAL_ADT;
        final_result.as.obj = (Obj *)result_adt;
        push(vm, final_result);
        return 0;
    }

    case INTR_WRITE_BIN:
    {
        CeraValue data_val = pop(vm);
        CeraValue path_val = pop(vm);

        char *file_path = flatten_char_list(path_val, NULL);
        ObjArray *arr = (ObjArray *)data_val.as.obj;
        FILE *f = fopen(file_path, "wb");

        CeraValue payload;
        bool is_ok = false;

        bool written = (f != NULL);
        for (int i = 0; written && i < arr->length; i++)
            written = (fputc((uint8_t)arr->elements[i].as.int_val, f) != EOF);
        if (f != NULL && fclose(f) != 0)
            written = false;

        if (!written)
        {
            payload.tag = VAL_STRING;
            payload.as.obj = (Obj *)newString("Failed to write binary file");
        }
        else
        {
            is_ok = true;
            payload.tag = VAL_UNIT;
            payload.as.int_val = 0;
        }

        ObjADT *adt = newResult(is_ok, payload);

        free(file_path);
        release(path_val);
        release(data_val);

        CeraValue res;
        res.tag = VAL_ADT;
        res.as.obj = (Obj *)adt;
        push(vm, res);
        return 0;
    }

    case INTR_LN:
    {
        CeraValue arg = pop(vm);
        CeraValue res;
        res.tag = VAL_FLOAT;
        res.as.float_val = log(arg.as.float_val);
        push(vm, res);
        return 0;
    }

    case INTR_FLOAT_POW:
    {
        CeraValue exp_val = pop(vm);
        CeraValue base_val = pop(vm);
        CeraValue res;
        res.tag = VAL_FLOAT;
        res.as.float_val = pow(base_val.as.float_val, exp_val.as.float_val);
        push(vm, res);
        return 0;
    }

    case INTR_THREADED_MAP:
    {
        CeraValue closure_val = pop(vm);
        CeraValue threads_val = pop(vm);
        CeraValue list_val = string_to_list(pop(vm));

        ObjClosure *mapped_func = (ObjClosure *)closure_val.as.obj;
        ObjList *target_list = (ObjList *)list_val.as.obj;

        int len = 0;
        ObjList *curr = target_list;
        while (curr != NULL)
        {
            len++;
            curr = (ObjList *)curr->tail.as.obj;
        }

        if (len == 0)
        {
            push(vm, list_val);
            release(closure_val);
            return 0;
        }

        int num_threads = reserve_threads(threads_val.as.int_val, len);

        int chunk_size = len / num_threads;
        int remainder = len % num_threads;

        pthread_t threads[num_threads];
        bool spawned[num_threads];
        WorkerState states[num_threads];

        pin_value(closure_val, vm->thread_depth + 1);
        pin_value(list_val, vm->thread_depth + 1);

        ObjList *chunk_start = target_list;
        for (int i = 0; i < num_threads; i++)
        {
            states[i].mapped_func = mapped_func;
            states[i].chunk_head = chunk_start;
            states[i].chunk_size = chunk_size + (i < remainder ? 1 : 0);
            states[i].active_module = vm->active_module;
            states[i].result_list.tag = VAL_LIST;
            states[i].result_list.as.obj = NULL;
            states[i].result_tail = NULL;

            states[i].thread_depth = vm->thread_depth + 1;

            // Notice we only spawn if we actually have more than 1 thread!
            // Otherwise it runs synchronously on the current thread to save POSIX overhead.
            spawned[i] = spawn_worker(&threads[i], run_worker, &states[i], num_threads);

            for (int j = 0; j < states[i].chunk_size; j++)
            {
                chunk_start = (ObjList *)chunk_start->tail.as.obj;
            }
        }

        for (int i = 0; i < num_threads; i++)
        {
            if (spawned[i]) pthread_join(threads[i], NULL);
        }

        // Release the resources back to the global pool
        free_threads(num_threads);

        CeraValue final_list;
        final_list.tag = VAL_LIST;
        final_list.as.obj = NULL;
        CeraValue *master_tail = &final_list;

        for (int i = 0; i < num_threads; i++)
        {
            if (states[i].result_list.as.obj != NULL)
            {
                *master_tail = states[i].result_list;
                master_tail = states[i].result_tail;
            }
        }

        unpin_value(closure_val, vm->thread_depth + 1);
        unpin_value(list_val, vm->thread_depth + 1);

        for (int i = 0; i < num_threads; i++)
        {
            free_arena(states[i].arena_ptr);
        }

        release(list_val);
        release(closure_val);

        push(vm, final_list);

        return 0;
    }

    case INTR_THREADED_MAP_POOLED:
    {
        CeraValue closure_val = pop(vm);
        CeraValue threads_val = pop(vm);
        CeraValue list_val = string_to_list(pop(vm));

        ObjClosure *mapped_func = (ObjClosure *)closure_val.as.obj;
        ObjList *target_list = (ObjList *)list_val.as.obj;

        int len = 0;
        ObjList *curr = target_list;
        while (curr != NULL)
        {
            len++;
            curr = (ObjList *)curr->tail.as.obj;
        }

        if (len == 0)
        {
            push(vm, list_val);
            release(closure_val);
            return 0;
        }

        int num_threads = reserve_threads(threads_val.as.int_val, len);

        CeraValue *input_array = malloc(sizeof(CeraValue) * len);
        CeraValue *result_array = malloc(sizeof(CeraValue) * len);
        
        curr = target_list;
        for (int i = 0; i < len; i++) {
            input_array[i] = curr->head;
            curr = (ObjList *)curr->tail.as.obj;
        }

        PoolSharedState shared;
        shared.input_array = input_array;
        shared.result_array = result_array;
        atomic_init(&shared.task_counter, 0); // Start at index 0
        shared.total_tasks = len;
        shared.mapped_func = mapped_func;
        shared.active_module = vm->active_module;

        pthread_t threads[num_threads];
        bool spawned[num_threads];
        PoolWorkerState states[num_threads];

        pin_value(closure_val, vm->thread_depth + 1);
        pin_value(list_val, vm->thread_depth + 1);

        for (int i = 0; i < num_threads; i++) {
            states[i].shared = &shared;
            states[i].thread_depth = vm->thread_depth + 1;
            spawned[i] = spawn_worker(&threads[i], run_pool_worker, &states[i], num_threads);
        }

        for (int i = 0; i < num_threads; i++) {
            if (spawned[i]) pthread_join(threads[i], NULL);
        }

        free_threads(num_threads);

        CeraValue current_tail;
        current_tail.tag = VAL_LIST;
        current_tail.as.obj = NULL;

        for (int i = len - 1; i >= 0; i--) {
            ObjList *node = (ObjList *)allocateObject(sizeof(ObjList), VAL_LIST);
            node->head = result_array[i];
            node->tail = current_tail;
            
            current_tail.tag = VAL_LIST;
            current_tail.as.obj = (Obj *)node;
        }

        unpin_value(closure_val, vm->thread_depth + 1);
        unpin_value(list_val, vm->thread_depth + 1);

        for (int i = 0; i < num_threads; i++) {
            free_arena(states[i].arena_ptr);
        }
        
        free(input_array);
        free(result_array);

        release(list_val);
        release(closure_val);

        push(vm, current_tail);
        return 0;
    }

    case INTR_THREADED_INVOKE:
    {
        CeraValue f2_val = pop(vm);
        CeraValue f1_val = pop(vm);
        
        InvokeWorkerState state1 = { (ObjClosure *)f1_val.as.obj, vm->active_module, NULL, {0}, vm->thread_depth + 1 };
        InvokeWorkerState state2 = { (ObjClosure *)f2_val.as.obj, vm->active_module, NULL, {0}, vm->thread_depth + 1 };

        int num_threads = (max_system_threads > 1) ? reserve_threads(2, 2) : 1;

        pthread_t thread1, thread2;
        pin_value(f1_val, vm->thread_depth + 1);
        pin_value(f2_val, vm->thread_depth + 1);

        bool spawned1 = spawn_worker(&thread1, run_invoke_worker, &state1, num_threads);
        bool spawned2 = spawn_worker(&thread2, run_invoke_worker, &state2, num_threads);

        if (spawned1) pthread_join(thread1, NULL);
        if (spawned2) pthread_join(thread2, NULL);
        
        free_threads(num_threads);

        ObjTuple *tuple = (ObjTuple *)allocateObject(sizeof(ObjTuple), VAL_TUPLE);
        tuple->length = 2;
        tuple->elements = malloc(sizeof(CeraValue) * 2);
        tuple->elements[0] = state1.result;
        tuple->elements[1] = state2.result;

        unpin_value(f1_val, vm->thread_depth + 1);
        unpin_value(f2_val, vm->thread_depth + 1);
        release(f1_val);
        release(f2_val);
        
        free_arena(state1.arena_ptr);
        free_arena(state2.arena_ptr);

        CeraValue res;
        res.tag = VAL_TUPLE;
        res.as.obj = (Obj *)tuple;
        push(vm, res);
        return 0;
    }

    case INTR_THREADED_FOLD:
    {
        CeraValue closure_val = pop(vm);
        CeraValue init_val = pop(vm);
        CeraValue threads_val = pop(vm);
        CeraValue list_val = string_to_list(pop(vm));

        ObjClosure *func = (ObjClosure *)closure_val.as.obj;
        ObjList *target_list = (ObjList *)list_val.as.obj;

        int len = 0;
        ObjList *curr = target_list;
        while (curr != NULL) { len++; curr = (ObjList *)curr->tail.as.obj; }

        if (len == 0)
        {
            push(vm, init_val);
            release(closure_val);
            release(list_val);
            return 0;
        }

        int num_threads = reserve_threads(threads_val.as.int_val, len);

        int chunk_size = len / num_threads;
        int remainder = len % num_threads;

        pthread_t threads[num_threads];
        bool spawned[num_threads];
        FoldWorkerState states[num_threads];

        pin_value(closure_val, vm->thread_depth + 1);
        pin_value(list_val, vm->thread_depth + 1);
        pin_value(init_val, vm->thread_depth + 1); 

        ObjList *chunk_start = target_list;
        for (int i = 0; i < num_threads; i++)
        {
            states[i].func = func;
            states[i].active_module = vm->active_module;
            states[i].chunk_head = chunk_start;
            states[i].chunk_size = chunk_size + (i < remainder ? 1 : 0);
            states[i].init_val = init_val;
            states[i].thread_depth = vm->thread_depth + 1;

            for (int j = 0; j < states[i].chunk_size; j++) {
                chunk_start = (ObjList *)chunk_start->tail.as.obj;
            }

            // init is only applied once, other chunks start from their first element
            if (i > 0) {
                states[i].init_val = states[i].chunk_head->head;
                states[i].chunk_head = (ObjList *)states[i].chunk_head->tail.as.obj;
                states[i].chunk_size--;
            }

            spawned[i] = spawn_worker(&threads[i], run_fold_worker, &states[i], num_threads);
        }

        for (int i = 0; i < num_threads; i++) {
            if (spawned[i]) pthread_join(threads[i], NULL);
        }
        
        free_threads(num_threads);

        // Combine the chunks
        ObjList nodes[num_threads];
        for (int i = 0; i < num_threads; i++) {
            nodes[i].head = states[i].result;
            nodes[i].tail.tag = VAL_LIST;
            nodes[i].tail.as.obj = (i + 1 < num_threads) ? (Obj *)&nodes[i + 1] : NULL;
        }

        FoldWorkerState master_state = states[0];
        if (num_threads > 1) {
            master_state.chunk_head = &nodes[1];
            master_state.chunk_size = num_threads - 1;
            master_state.init_val = states[0].result;
            spawn_worker(NULL, run_fold_worker, &master_state, 1);

            free_arena(master_state.arena_ptr);
            for (int i = 0; i < num_threads; i++)
                release(states[i].result);
        }

        // Cleanup all worker arenas
        for (int i = 0; i < num_threads; i++) {
            free_arena(states[i].arena_ptr);
        }
        
        unpin_value(init_val, vm->thread_depth + 1);
        unpin_value(closure_val, vm->thread_depth + 1);
        unpin_value(list_val, vm->thread_depth + 1);

        release(init_val);
        release(closure_val);
        release(list_val);

        push(vm, master_state.result);
        return 0;
    }

    default:
        log_error("Fatal: Unimplemented intrinsic ID: %d", intrinsic_id);
        return 1;
    }
}