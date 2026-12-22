#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include <unistd.h>
#include <ffi.h>
#include "vm.h"
#include "memory.h"
#include "logger.h"
#include "intrinsic.h"

#ifdef _WIN32
#include <windows.h>
#define dlopen(filename, flags) LoadLibraryA(filename)
#define dlsym(handle, symbol) (void *)GetProcAddress((HMODULE)handle, symbol)
#define RTLD_NOW 0
#define RTLD_GLOBAL 0
#define LIB_EXTENSION ".dll"

static char dlerror_buf[256];
static char *dlerror(void)
{
    DWORD err = GetLastError();
    if (err == 0)
        return "No error";
    FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                   NULL, err, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
                   dlerror_buf, sizeof(dlerror_buf), NULL);
    return dlerror_buf;
}
#else
#include <dlfcn.h>
#ifdef __APPLE__
#define LIB_EXTENSION ".dylib"
#else
#define LIB_EXTENSION ".so"
#endif
#endif

// #define DEBUG_TRACE_EXECUTION // to comment out for actual builds

void initVM(VM *vm, Module *module, int argc, char **argv)
{
    log_info("Initializing Virtual Machine execution state...");

    extern int max_system_threads;
    if (max_system_threads == 0)
    {
#ifdef _WIN32
        SYSTEM_INFO sysinfo;
        GetSystemInfo(&sysinfo);
        max_system_threads = sysinfo.dwNumberOfProcessors;
#elif defined(_SC_NPROCESSORS_ONLN)
        max_system_threads = (int)sysconf(_SC_NPROCESSORS_ONLN);
#else
        max_system_threads = 4; // Safe universal fallback
#endif
        if (max_system_threads < 1)
            max_system_threads = 4;
    }
    log_info("Hardware thread limit dynamically set to: %d", max_system_threads);

    srand((unsigned int)time(NULL));

    vm->stack_top = vm->stack;
    vm->frame_count = 0;
    vm->active_module = module;
    vm->open_upvalues = NULL;
    vm->thread_depth = 0;

    if (module->entry_index == -1)
    {
        log_error("Fatal: No entry point defined in module");
        exit(1);
    }

    CompiledFunction *entry_func = &module->functions[module->entry_index];
    log_detail("Binding entry point to Function Index: %d", module->entry_index);

    ObjClosure *entry_closure = newClosure(module->entry_index, entry_func->arity, 0);

    CeraValue closure_val;
    closure_val.tag = VAL_CLOSURE;
    closure_val.as.obj = (Obj *)entry_closure;
    push(vm, closure_val);

    ObjArray *args_array = newArray(argc);

    for (int i = 0; i < argc; i++)
    {
        CeraValue arg_val;
        arg_val.tag = VAL_STRING;
        arg_val.as.obj = (Obj *)newString(argv[i]);
        args_array->elements[i] = arg_val;
    }

    CeraValue args_val;
    args_val.tag = VAL_ARRAY;
    args_val.as.obj = (Obj *)args_array;
    push(vm, args_val);

    CallFrame *frame = &vm->frames[vm->frame_count++];
    frame->closure = entry_closure;
    frame->function_index = module->entry_index;
    frame->ip = entry_func->code;

    frame->slots = vm->stack;
}

#define BINARY_INT_OP(op)                              \
    do                                                 \
    {                                                  \
        CeraValue b = pop(vm);                         \
        CeraValue a = pop(vm);                         \
        CeraValue res;                                 \
        res.tag = VAL_INT;                             \
        res.as.int_val = a.as.int_val op b.as.int_val; \
        push(vm, res);                                 \
    } while (false)

#define BINARY_BOOL_OP(op)                                                                                           \
    do                                                                                                               \
    {                                                                                                                \
        CeraValue b = pop(vm);                                                                                       \
        CeraValue a = pop(vm);                                                                                       \
        CeraValue res;                                                                                               \
        res.tag = VAL_BOOL;                                                                                          \
        bool a_is_str_like = (a.tag == VAL_STRING || a.tag == VAL_LIST);                                             \
        bool b_is_str_like = (b.tag == VAL_STRING || b.tag == VAL_LIST);                                             \
        if (a_is_str_like && b_is_str_like)                                                                          \
        {                                                                                                            \
            char *strA = flatten_char_list(a, NULL);                                                                 \
            char *strB = flatten_char_list(b, NULL);                                                                 \
            res.as.int_val = (strcmp(strA, strB) op 0) ? 1 : 0;                                                      \
            free(strA);                                                                                              \
            free(strB);                                                                                              \
        }                                                                                                            \
        else if (a.tag != b.tag)                                                                                     \
        {                                                                                                            \
            log_error("Type mismatch during comparison: left tag=%d right tag=%d", a.tag, b.tag);                    \
            return 1;                                                                                                \
        }                                                                                                            \
        else if (a.tag == VAL_INT || a.tag == VAL_BOOL || a.tag == VAL_CHAR || a.tag == VAL_UNIT)                    \
        {                                                                                                            \
            res.as.int_val = (a.as.int_val op b.as.int_val) ? 1 : 0;                                                 \
        }                                                                                                            \
        else if (a.tag == VAL_FLOAT)                                                                                 \
        {                                                                                                            \
            res.as.int_val = (a.as.float_val op b.as.float_val) ? 1 : 0;                                             \
        }                                                                                                            \
        else                                                                                                         \
        {                                                                                                            \
            RUNTIME_ERROR(vm, "Invalid or unimplemented types for comparison. Received tags: %d, %d", a.tag, b.tag); \
        }                                                                                                            \
        release(a);                                                                                                  \
        release(b);                                                                                                  \
        push(vm, res);                                                                                               \
    } while (false)

#define EQUALITY_OP(negate)                              \
    do                                                   \
    {                                                    \
        CeraValue b = pop(vm);                           \
        CeraValue a = pop(vm);                           \
        CeraValue res;                                   \
        res.tag = VAL_BOOL;                              \
        bool eq = values_equal(a, b);                    \
        res.as.int_val = ((negate) ? !eq : eq) ? 1 : 0;  \
        release(a);                                      \
        release(b);                                      \
        push(vm, res);                                   \
    } while (false)

#define BINARY_NUM_OP(op)                                        \
    do                                                           \
    {                                                            \
        CeraValue b = pop(vm);                                   \
        CeraValue a = pop(vm);                                   \
        CeraValue res;                                           \
        if (a.tag == VAL_FLOAT)                                  \
        {                                                        \
            res.tag = VAL_FLOAT;                                 \
            res.as.float_val = a.as.float_val op b.as.float_val; \
        }                                                        \
        else                                                     \
        {                                                        \
            res.tag = VAL_INT;                                   \
            res.as.int_val = a.as.int_val op b.as.int_val;       \
        }                                                        \
        push(vm, res);                                           \
    } while (false)

#define FUSED_RELATIONAL_JUMP(op)                      \
    do                                                 \
    {                                                  \
        uint16_t offset = READ_SHORT();                \
        CeraValue b = pop(vm);                         \
        CeraValue a = pop(vm);                         \
        bool cond = false;                             \
        if (a.tag == VAL_STRING || a.tag == VAL_LIST)  \
        {                                              \
            char *strA = flatten_char_list(a, NULL);   \
            char *strB = flatten_char_list(b, NULL);   \
            cond = (strcmp(strA, strB) op 0);          \
            free(strA);                                \
            free(strB);                                \
        }                                              \
        else if (a.tag == VAL_FLOAT)                   \
        {                                              \
            cond = (a.as.float_val op b.as.float_val); \
        }                                              \
        else                                           \
        {                                              \
            cond = (a.as.int_val op b.as.int_val);     \
        }                                              \
        release(a);                                    \
        release(b);                                    \
        if (!cond)                                     \
            frame->ip += offset;                       \
    } while (false)

#define FUSED_EQUALITY_JUMP(negate)          \
    do                                       \
    {                                        \
        uint16_t offset = READ_SHORT();      \
        CeraValue b = pop(vm);               \
        CeraValue a = pop(vm);               \
        bool eq = values_equal(a, b);        \
        bool cond = (negate) ? !eq : eq;     \
        release(a);                          \
        release(b);                          \
        if (!cond)                           \
            frame->ip += offset;             \
    } while (false)

#define READ_BYTE() (*frame->ip++)
#define READ_SHORT() (frame->ip += 2, (uint16_t)(frame->ip[-2] | (frame->ip[-1] << 8)))
#define READ_CONSTANT() (active_function->constants[READ_BYTE()])
#define READ_CONSTANT_LONG() (active_function->constants[READ_SHORT()])
#define PEEK(distance) (vm->stack_top[-1 - (distance)])

static CompiledFunction *get_function(Module *module, int target_index)
{
    for (uint32_t i = 0; i < module->function_count; i++)
    {
        if (module->functions[i].index == target_index)
        {
            return &module->functions[i];
        }
    }
    return NULL;
}

// f(a, b) and f((a, b)) have the same type, as do f() and f(())
static uint8_t adapt_arguments(VM *vm, uint8_t arg_count, uint8_t arity)
{
    if (arity == 0)
    {
        release(pop(vm));
    }
    else if (arg_count == 0)
    {
        CeraValue unit;
        unit.tag = VAL_UNIT;
        unit.as.int_val = 0;
        push(vm, unit);
    }
    else if (arity == 1)
    {
        ObjTuple *tuple = (ObjTuple *)allocateObject(sizeof(ObjTuple), VAL_TUPLE);
        tuple->length = arg_count;
        tuple->elements = malloc(sizeof(CeraValue) * arg_count);
        for (int i = arg_count - 1; i >= 0; i--)
            tuple->elements[i] = pop(vm);

        CeraValue packed;
        packed.tag = VAL_TUPLE;
        packed.as.obj = (Obj *)tuple;
        push(vm, packed);
    }
    else
    {
        CeraValue packed = pop(vm);
        ObjTuple *tuple = (ObjTuple *)packed.as.obj;
        for (int i = 0; i < tuple->length; i++)
        {
            retain(tuple->elements[i]);
            push(vm, tuple->elements[i]);
        }
        release(packed);
    }
    return arity;
}

static inline bool stack_is_full(VM *vm)
{
    return vm->frame_count == FRAMES_MAX || vm->stack_top > vm->stack + STACK_MAX - STACK_RESERVE;
}

int call_function(VM *vm, ObjClosure *closure, uint8_t arg_count)
{
    CompiledFunction *func = get_function(vm->active_module, closure->function_index);

    if (arg_count != func->arity)
        arg_count = adapt_arguments(vm, arg_count, func->arity);

    if (stack_is_full(vm))
    {
        log_error("Stack overflow, infinite recursion detected");
        return 1;
    }

    CallFrame *frame = &vm->frames[vm->frame_count++];
    frame->closure = closure;
    frame->function_index = closure->function_index;
    frame->ip = func->code;
    frame->slots = vm->stack_top - arg_count - 1;
    return 0;
}

static int call_static_function(VM *vm, uint32_t func_index, uint8_t arg_count)
{
    CompiledFunction *func = get_function(vm->active_module, func_index);

    if (arg_count != func->arity)
        arg_count = adapt_arguments(vm, arg_count, func->arity);

    if (stack_is_full(vm))
    {
        log_error("Stack overflow, infinite recursion detected");
        return 1;
    }

    CallFrame *frame = &vm->frames[vm->frame_count++];
    frame->closure = NULL; // No dynamic memory
    frame->function_index = func_index;
    frame->ip = func->code;
    frame->slots = vm->stack_top - arg_count - 1;

    return 0;
}

char *flatten_char_list(CeraValue val, uint32_t *length)
{
    char *buf;
    uint32_t size = 0;

    if (val.tag == VAL_STRING)
    {
        ObjString *str = (ObjString *)val.as.obj;
        size = str->length;
        buf = malloc(size + 1);
        memcpy(buf, str->chars, size);
    }
    else
    {
        size_t len = 0;
        for (ObjList *curr = (ObjList *)val.as.obj; val.tag == VAL_LIST && curr != NULL; curr = (ObjList *)curr->tail.as.obj)
            len++;

        buf = malloc(len * 4 + 1); // max 4 bytes per char
        for (ObjList *curr = (ObjList *)val.as.obj; len > 0; curr = (ObjList *)curr->tail.as.obj, len--)
            size += utf8_encode(curr->head.as.int_val, buf + size);
    }

    buf[size] = '\0';
    if (length != NULL)
        *length = size;
    return buf;
}

typedef struct
{
    CeraValue val;
    uint32_t idx;
} SeqCursor;

static bool seq_cursor_empty(SeqCursor *c)
{
    if (c->val.tag == VAL_STRING)
    {
        ObjString *s = (ObjString *)c->val.as.obj;
        return s == NULL || c->idx >= s->length;
    }
    return c->val.as.obj == NULL;
}

static CeraValue seq_cursor_head(SeqCursor *c)
{
    if (c->val.tag == VAL_STRING)
    {
        ObjString *s = (ObjString *)c->val.as.obj;
        CeraValue h;
        uint32_t size;
        h.tag = VAL_CHAR;
        h.as.int_val = utf8_decode(s->chars + c->idx, s->length - c->idx, &size);
        return h;
    }
    return ((ObjList *)c->val.as.obj)->head;
}

static void seq_cursor_advance(SeqCursor *c)
{
    if (c->val.tag == VAL_STRING)
    {
        ObjString *s = (ObjString *)c->val.as.obj;
        uint32_t size;
        utf8_decode(s->chars + c->idx, s->length - c->idx, &size);
        c->idx += size;
        return;
    }
    c->val = ((ObjList *)c->val.as.obj)->tail;
    c->idx = 0;
}

static bool values_equal(CeraValue a, CeraValue b);

static bool sequences_equal(CeraValue a, CeraValue b)
{
    SeqCursor ca = {a, 0};
    SeqCursor cb = {b, 0};

    while (!seq_cursor_empty(&ca) && !seq_cursor_empty(&cb))
    {
        if (!values_equal(seq_cursor_head(&ca), seq_cursor_head(&cb)))
            return false;

        seq_cursor_advance(&ca);
        seq_cursor_advance(&cb);
    }

    return seq_cursor_empty(&ca) && seq_cursor_empty(&cb);
}

static bool values_equal(CeraValue a, CeraValue b)
{
compare:; // loops on the last value, to not overflow the C stack
    bool a_seq = (a.tag == VAL_STRING || a.tag == VAL_LIST);
    bool b_seq = (b.tag == VAL_STRING || b.tag == VAL_LIST);

    if (a_seq && b_seq)
        return sequences_equal(a, b);

    if (a.tag != b.tag)
        return false;

    switch (a.tag)
    {
    case VAL_INT:
    case VAL_BOOL:
    case VAL_CHAR:
    case VAL_UNIT:
        return a.as.int_val == b.as.int_val;

    case VAL_FLOAT:
        return a.as.float_val == b.as.float_val;

    case VAL_ADT:
    {
        ObjADT *x = (ObjADT *)a.as.obj;
        ObjADT *y = (ObjADT *)b.as.obj;

        if (x == NULL || y == NULL)
            return x == y;
        if (x->adt_tag != y->adt_tag)
            return false;

        a = x->payload;
        b = y->payload;
        goto compare;
    }

    case VAL_TUPLE:
    {
        ObjTuple *x = (ObjTuple *)a.as.obj;
        ObjTuple *y = (ObjTuple *)b.as.obj;

        if (x == NULL || y == NULL)
            return x == y;
        if (x->length != y->length)
            return false;

        for (int i = 0; i < x->length - 1; i++)
            if (!values_equal(x->elements[i], y->elements[i]))
                return false;

        a = x->elements[x->length - 1];
        b = y->elements[y->length - 1];
        goto compare;
    }

    case VAL_ARRAY:
    {
        ObjArray *x = (ObjArray *)a.as.obj;
        ObjArray *y = (ObjArray *)b.as.obj;

        if (x == NULL || y == NULL)
            return x == y;
        if (x->length != y->length)
            return false;

        for (int i = 0; i < x->length; i++)
            if (!values_equal(x->elements[i], y->elements[i]))
                return false;

        return true;
    }

    default:
        return a.as.obj == b.as.obj;
    }
}

static void close_upvalues(VM *vm, CeraValue *last)
{
    while (vm->open_upvalues != NULL && vm->open_upvalues->location >= last)
    {
        ObjUpvalue *upvalue = vm->open_upvalues;

        upvalue->closed_value = *upvalue->location;
        retain(upvalue->closed_value);
        upvalue->location = &upvalue->closed_value;
        vm->open_upvalues = upvalue->next;

        upvalue->header.ref_count--;
        if (upvalue->header.ref_count == 0)
        {
            release(upvalue->closed_value);
            free(upvalue);
        }
    }
}

static ObjUpvalue *capture_upvalue(VM *vm, CeraValue *local)
{
    ObjUpvalue *prev_upvalue = NULL;
    ObjUpvalue *upvalue = vm->open_upvalues;

    while (upvalue != NULL && upvalue->location > local)
    {
        prev_upvalue = upvalue;
        upvalue = upvalue->next;
    }

    if (upvalue != NULL && upvalue->location == local)
    {
        upvalue->header.ref_count++;
        return upvalue;
    }

    ObjUpvalue *created_upvalue = malloc(sizeof(ObjUpvalue));
    created_upvalue->header.type = 0;

    created_upvalue->header.ref_count = 2;

    created_upvalue->header.is_arena = 0;
    created_upvalue->header.is_pinned = 0;

    created_upvalue->location = local;
    created_upvalue->closed_value.tag = VAL_INT;
    created_upvalue->closed_value.as.int_val = 0;
    created_upvalue->next = upvalue;

    if (prev_upvalue == NULL)
    {
        vm->open_upvalues = created_upvalue;
    }
    else
    {
        prev_upvalue->next = created_upvalue;
    }

    return created_upvalue;
}

static inline void populate_seq_from_stack(VM *vm, CeraValue *elements, int length)
{
    for (int i = length - 1; i >= 0; i--)
    {
        elements[i] = pop(vm);
    }
}

void freeVM(VM *vm)
{
    log_info("Tearing down Virtual Machine...");

    close_upvalues(vm, vm->stack);

    while (vm->stack_top > vm->stack)
    {
        CeraValue popped = pop(vm);
        release(popped);
    }
}

static void print_stack_trace(VM *vm)
{
    log_error("--- CeraVM Stack Trace ---");
    for (int i = vm->frame_count - 1; i >= 0; i--)
    {
        if (vm->frame_count - i > 50)
        {
            log_error("  ... %d more frames", i + 1);
            break;
        }

        CallFrame *frame = &vm->frames[i];
        CompiledFunction *func = get_function(vm->active_module, frame->function_index);

        int offset = (int)(frame->ip - func->code - 1);
        log_error("  [Frame %d] Function Index: %d at instruction offset: %04d", i, func->index, offset);
    }
}

#define RUNTIME_ERROR(vm, fmt, ...)    \
    do                                 \
    {                                  \
        log_error(fmt, ##__VA_ARGS__); \
        print_stack_trace(vm);         \
        return 1;                      \
    } while (false)

int runVM(VM *vm)
{
    CallFrame *frame = &vm->frames[vm->frame_count - 1];
    CompiledFunction *active_function = get_function(vm->active_module, frame->function_index);

    for (;;)
    {

        uint8_t instruction = READ_BYTE();

#ifdef DEBUG_TRACE_EXECUTION
        if (log_detailed)
        {
            dump_stack(vm->stack, vm->stack_top);
            int offset = (int)(frame->ip - active_function->code);
            log_detail("Executing OpCode %02x at offset %04d", instruction, offset);
        }
#endif

        switch (instruction)
        {
        case OP_NOP:
            break;
        case OP_POP:
            release(pop(vm));
            break;

        case OP_LOAD_CONST:
        {
            CeraValue constant = READ_CONSTANT();
            retain(constant);
            push(vm, constant);
            break;
        }

        case OP_LOAD_CONST_LONG:
        {
            CeraValue constant = READ_CONSTANT_LONG();
            retain(constant);
            push(vm, constant);
            break;
        }

        case OP_PUSH_0:
        {
            CeraValue v;
            v.tag = VAL_INT;
            v.as.int_val = 0;
            push(vm, v);
            break;
        }

        case OP_PUSH_1:
        {
            CeraValue v;
            v.tag = VAL_INT;
            v.as.int_val = 1;
            push(vm, v);
            break;
        }

        case OP_PUSH_BYTE:
        {
            CeraValue v;
            v.tag = VAL_INT;
            v.as.int_val = (int8_t)READ_BYTE();
            push(vm, v);
            break;
        }

        case OP_PUSH_TRUE:
        {
            CeraValue v;
            v.tag = VAL_BOOL;
            v.as.int_val = 1;
            push(vm, v);
            break;
        }

        case OP_PUSH_FALSE:
        {
            CeraValue v;
            v.tag = VAL_BOOL;
            v.as.int_val = 0;
            push(vm, v);
            break;
        }

        case OP_PUSH_UNIT:
        {
            CeraValue v;
            v.tag = VAL_UNIT;
            v.as.int_val = 0;
            push(vm, v);
            break;
        }

        case OP_PUSH_CHAR:
        {
            uint8_t b1 = READ_BYTE();
            uint8_t b2 = READ_BYTE();
            uint8_t b3 = READ_BYTE();
            uint8_t b4 = READ_BYTE();

            uint32_t char_val = (uint32_t)(b1 | (b2 << 8) | (b3 << 16) | (b4 << 24));

            CeraValue v;
            v.tag = VAL_CHAR;
            v.as.int_val = char_val;
            push(vm, v);
            break;
        }

        case OP_LOAD_LOCAL:
        {
            uint8_t slot = READ_BYTE();
            CeraValue local = frame->slots[slot];
            retain(local);
            push(vm, local);
            break;
        }

        case OP_STORE_LOCAL:
        {
            uint8_t slot = READ_BYTE();
            release(frame->slots[slot]);
            CeraValue value = PEEK(0);
            retain(value);
            frame->slots[slot] = value;
            break;
        }

        case OP_LOAD_FUNCTION:
        {
            uint8_t index = READ_BYTE();
            CeraValue v;
            v.tag = VAL_INT;
            v.as.int_val = index;
            push(vm, v);
            break;
        }

        case OP_LOAD_FUNCTION_LONG:
        {
            uint16_t index = READ_SHORT();
            CeraValue v;
            v.tag = VAL_INT;
            v.as.int_val = index;
            push(vm, v);
            break;
        }

        case OP_CLOSE_UPVALUES:
        {
            uint8_t slot = READ_BYTE();
            close_upvalues(vm, frame->slots + slot);
            break;
        }

        case OP_LOAD_UPVALUE:
        {
            uint8_t slot = READ_BYTE();
            CeraValue upvalue = *frame->closure->upvalues[slot]->location;
            retain(upvalue);
            push(vm, upvalue);
            break;
        }

        case OP_ADD:
            BINARY_NUM_OP(+);
            break;
        case OP_SUB:
            BINARY_NUM_OP(-);
            break;
        case OP_MUL:
            BINARY_NUM_OP(*);
            break;
        case OP_DIV:
            if (PEEK(0).tag == VAL_INT && PEEK(0).as.int_val == 0)
                RUNTIME_ERROR(vm, "Division by zero");
            if (PEEK(0).tag == VAL_INT && PEEK(0).as.int_val == -1) // INT64_MIN / -1 traps
            {
                pop(vm);
                PEEK(0).as.int_val = (int64_t)(0 - (uint64_t)PEEK(0).as.int_val);
                break;
            }
            BINARY_NUM_OP(/);
            break;
        case OP_MOD:
            if (PEEK(0).tag == VAL_FLOAT)
            {
                CeraValue b = pop(vm);
                PEEK(0).as.float_val = fmod(PEEK(0).as.float_val, b.as.float_val);
                break;
            }
            if (PEEK(0).as.int_val == 0)
                RUNTIME_ERROR(vm, "Division by zero");
            if (PEEK(0).as.int_val == -1)
            {
                pop(vm);
                PEEK(0).as.int_val = 0;
                break;
            }
            BINARY_INT_OP(%);
            break;

        case OP_ADD_1:
        {
            CeraValue a = pop(vm);
            if (a.tag == VAL_FLOAT)
                a.as.float_val += 1.0;
            else
                a.as.int_val += 1;
            push(vm, a);
            break;
        }

        case OP_SUB_1:
        {
            CeraValue a = pop(vm);
            if (a.tag == VAL_FLOAT)
                a.as.float_val -= 1.0;
            else
                a.as.int_val -= 1;
            push(vm, a);
            break;
        }

        case OP_NEGATE:
        {
            CeraValue a = pop(vm);
            if (a.tag == VAL_INT)
                a.as.int_val = (int64_t)(0 - (uint64_t)a.as.int_val);
            else if (a.tag == VAL_FLOAT)
                a.as.float_val = -a.as.float_val;
            else
                RUNTIME_ERROR(vm, "Cannot negate non-number. Received tag: %d", a.tag);
            push(vm, a);
            break;
        }

        case OP_BIT_AND:
            BINARY_INT_OP(&);
            break;
        case OP_BIT_OR:
            BINARY_INT_OP(|);
            break;
        case OP_BIT_XOR:
            BINARY_INT_OP(^);
            break;
        case OP_SHL:
            BINARY_INT_OP(<<);
            break;
        case OP_SHR:
            BINARY_INT_OP(>>);
            break;

        case OP_BIT_NOT:
        {
            CeraValue a = pop(vm);
            a.as.int_val = ~a.as.int_val;
            push(vm, a);
            break;
        }

        case OP_EQ:
            EQUALITY_OP(false);
            break;
        case OP_NEQ:
            EQUALITY_OP(true);
            break;
        case OP_LT:
            BINARY_BOOL_OP(<);
            break;
        case OP_GT:
            BINARY_BOOL_OP(>);
            break;
        case OP_LTE:
            BINARY_BOOL_OP(<=);
            break;
        case OP_GTE:
            BINARY_BOOL_OP(>=);
            break;

        case OP_NOT:
        {
            CeraValue a = pop(vm);
            a.as.int_val = (a.as.int_val == 0) ? 1 : 0;
            push(vm, a);
            break;
        }

        case OP_JUMP:
        {
            uint16_t offset = READ_SHORT();
            frame->ip += offset;
            break;
        }

        case OP_JUMP_IF_FALSE:
        {
            uint16_t offset = READ_SHORT();
            CeraValue condition = pop(vm);
            if (condition.as.int_val == 0)
                frame->ip += offset;
            break;
        }

        case OP_JUMP_IF_TRUE:
        {
            uint16_t offset = READ_SHORT();
            CeraValue condition = pop(vm);
            if (condition.as.int_val == 1)
                frame->ip += offset;
            break;
        }

        case OP_JUMP_IF_FALSE_EQ:
            FUSED_EQUALITY_JUMP(false);
            break;
        case OP_JUMP_IF_FALSE_NEQ:
            FUSED_EQUALITY_JUMP(true);
            break;
        case OP_JUMP_IF_FALSE_LT:
            FUSED_RELATIONAL_JUMP(<);
            break;
        case OP_JUMP_IF_FALSE_LTE:
            FUSED_RELATIONAL_JUMP(<=);
            break;
        case OP_JUMP_IF_FALSE_GT:
            FUSED_RELATIONAL_JUMP(>);
            break;
        case OP_JUMP_IF_FALSE_GTE:
            FUSED_RELATIONAL_JUMP(>=);
            break;

        case OP_JUMP_IF_FALSE_PEEK:
        {
            uint16_t offset = READ_SHORT();
            if (PEEK(0).as.int_val == 0)
                frame->ip += offset;
            break;
        }

        case OP_JUMP_IF_TRUE_PEEK:
        {
            uint16_t offset = READ_SHORT();
            if (PEEK(0).as.int_val == 1)
                frame->ip += offset;
            break;
        }

        case OP_JUMP_IF_LOCAL_NOT_EQ_CONST:
        {
            uint8_t local_slot = READ_BYTE();
            uint8_t const_idx = READ_BYTE();
            uint16_t offset = READ_SHORT();

            CeraValue a = frame->slots[local_slot];
            CeraValue b = active_function->constants[const_idx];
            bool matches = values_equal(a, b);

            if (!matches)
                frame->ip += offset;
            break;
        }

        case OP_RETURN:
        {
            CeraValue result = pop(vm);
            close_upvalues(vm, frame->slots);

            vm->frame_count--;

            while (vm->stack_top > frame->slots)
            {
                release(pop(vm));
            }

            push(vm, result);

            if (vm->frame_count == 0)
            {
                // The main program OR the worker thread terminated cleanly
                return 0;
            }

            frame = &vm->frames[vm->frame_count - 1];
            active_function = get_function(vm->active_module, frame->function_index);
            break;
        }

        case OP_CALL:
        {
            uint8_t arg_count = READ_BYTE();
            CeraValue callee = PEEK(arg_count);

            if (callee.tag != VAL_CLOSURE)
                RUNTIME_ERROR(vm, "Attempted to call a non-function value. Received tag: %d", callee.tag);
            if (call_function(vm, (ObjClosure *)callee.as.obj, arg_count) != 0)
            {
                return 1;
            }

            frame = &vm->frames[vm->frame_count - 1];
            active_function = get_function(vm->active_module, frame->closure->function_index);
            break;
        }

        case OP_CALL_INTRINSIC:
            uint8_t intrinsic_id = READ_BYTE();
            frame->ip++;
            if (execute_intrinsic(vm, intrinsic_id) != 0)
            {
                return 1;
            }
            break;

        case OP_TAIL_CALL:
        {
            uint8_t arg_count = READ_BYTE();
            CeraValue callee = PEEK(arg_count);

            if (callee.tag != VAL_CLOSURE)
                RUNTIME_ERROR(vm, "Attempted to tail-call a non-function value. Received tag: %d", callee.tag);

            ObjClosure *closure = (ObjClosure *)callee.as.obj;
            CompiledFunction *func = get_function(vm->active_module, closure->function_index);

            if (func == NULL)
            {
                log_error("Fatal: Unknown function index %d in tail call", closure->function_index);
                return 1;
            }
            if (func->code_size == 0)
            {
                log_error("Fatal: Function %d has 0 bytes of bytecode", func->index);
                return 1;
            }

            if (arg_count != func->arity)
                arg_count = adapt_arguments(vm, arg_count, func->arity);

            close_upvalues(vm, frame->slots);

            CeraValue *temp_args = malloc(sizeof(CeraValue) * (arg_count + 1));
            for (int i = 0; i <= arg_count; i++)
            {
                temp_args[i] = PEEK(arg_count - i);
                retain(temp_args[i]);
            }

            while (vm->stack_top > frame->slots)
            {
                release(pop(vm));
            }

            for (int i = 0; i <= arg_count; i++)
            {
                push(vm, temp_args[i]);
            }
            free(temp_args);

            frame->closure = closure;
            frame->function_index = closure->function_index;
            frame->ip = func->code;
            active_function = func;
            break;
        }

        case OP_MAKE_CLOSURE:
        {
            uint8_t upvalue_count = READ_BYTE();
            CeraValue func_val = pop(vm);
            if (func_val.tag != VAL_INT)
                RUNTIME_ERROR(vm, "OP_MAKE_CLOSURE expected int on stack. Received tag: %d", func_val.tag);

            uint32_t func_index = (uint32_t)func_val.as.int_val;
            CompiledFunction *function = get_function(vm->active_module, func_index);

            if (function == NULL)
            {
                log_error("Fatal: Attempted to make closure for unknown function index %d", func_index);
                return 1;
            }

            ObjClosure *closure = newClosure(func_index, function->arity, upvalue_count);

            for (int i = 0; i < upvalue_count; i++)
            {
                uint8_t is_local = READ_BYTE();
                uint8_t index = READ_BYTE();

                if (is_local)
                {
                    closure->upvalues[i] = capture_upvalue(vm, frame->slots + index);
                }
                else
                {
                    closure->upvalues[i] = frame->closure->upvalues[index];
                    if (!closure->upvalues[i]->header.is_pinned)
                        closure->upvalues[i]->header.ref_count++;
                }
            }

            CeraValue closure_val;
            closure_val.tag = VAL_CLOSURE;
            closure_val.as.obj = (Obj *)closure;
            push(vm, closure_val);
            break;
        }

        case OP_CALL_GLOBAL:
        {
            uint8_t func_index = READ_BYTE();
            uint8_t arg_count = READ_BYTE();

            if (call_static_function(vm, func_index, arg_count) != 0)
                return 1;

            frame = &vm->frames[vm->frame_count - 1];
            active_function = get_function(vm->active_module, frame->function_index);
            break;
        }

        case OP_CALL_GLOBAL_LONG:
        {
            uint16_t func_index = READ_SHORT();
            uint8_t arg_count = READ_BYTE();

            if (call_static_function(vm, func_index, arg_count) != 0)
                return 1;

            frame = &vm->frames[vm->frame_count - 1];
            active_function = get_function(vm->active_module, frame->function_index);
            break;
        }

        case OP_TAIL_CALL_GLOBAL:
        {
            uint8_t func_index = READ_BYTE();
            uint8_t arg_count = READ_BYTE();

            CompiledFunction *func = get_function(vm->active_module, func_index);

            if (func == NULL)
            {
                log_error("Fatal: Unknown function index %d in static tail call", func_index);
                return 1;
            }
            if (func->code_size == 0)
            {
                log_error("Fatal: Function %d has 0 bytes of bytecode", func->index);
                return 1;
            }

            if (arg_count != func->arity)
                arg_count = adapt_arguments(vm, arg_count, func->arity);

            close_upvalues(vm, frame->slots);

            CeraValue *temp_args = NULL;
            if (arg_count > 0)
            {
                temp_args = malloc(sizeof(CeraValue) * arg_count);
                for (int i = 0; i < arg_count; i++)
                {
                    temp_args[i] = PEEK(arg_count - 1 - i);
                    retain(temp_args[i]);
                }
            }

            while (vm->stack_top > frame->slots)
            {
                release(pop(vm));
            }

            CeraValue padding;
            padding.tag = VAL_UNIT;
            padding.as.int_val = 0;
            push(vm, padding);

            if (arg_count > 0)
            {
                for (int i = 0; i < arg_count; i++)
                {
                    push(vm, temp_args[i]);
                }
                free(temp_args);
            }

            frame->closure = NULL;
            frame->function_index = func_index;
            frame->ip = func->code;
            active_function = func;
            break;
        }

        case OP_TAIL_CALL_GLOBAL_LONG:
        {
            uint16_t func_index = READ_SHORT();
            uint8_t arg_count = READ_BYTE();

            CompiledFunction *func = get_function(vm->active_module, func_index);

            if (func == NULL)
            {
                log_error("Fatal: Unknown function index %d in static tail call", func_index);
                return 1;
            }
            if (func->code_size == 0)
            {
                log_error("Fatal: Function %d has 0 bytes of bytecode", func->index);
                return 1;
            }

            if (arg_count != func->arity)
                arg_count = adapt_arguments(vm, arg_count, func->arity);

            close_upvalues(vm, frame->slots);

            CeraValue *temp_args = NULL;
            if (arg_count > 0)
            {
                temp_args = malloc(sizeof(CeraValue) * arg_count);
                for (int i = 0; i < arg_count; i++)
                {
                    temp_args[i] = PEEK(arg_count - 1 - i);
                    retain(temp_args[i]);
                }
            }

            while (vm->stack_top > frame->slots)
            {
                release(pop(vm));
            }

            CeraValue padding;
            padding.tag = VAL_UNIT;
            padding.as.int_val = 0;
            push(vm, padding);

            if (arg_count > 0)
            {
                for (int i = 0; i < arg_count; i++)
                {
                    push(vm, temp_args[i]);
                }
                free(temp_args);
            }

            frame->closure = NULL;
            frame->function_index = func_index;
            frame->ip = func->code;
            active_function = func;
            break;
        }

        case OP_ALLOC_CON:
        {
            uint8_t tag_id = READ_BYTE();
            CeraValue payload = pop(vm);

            ObjADT *adt = (ObjADT *)allocateObject(sizeof(ObjADT), VAL_ADT);
            adt->adt_tag = tag_id;
            adt->payload = payload;

            CeraValue res;
            res.tag = VAL_ADT;
            res.as.obj = (Obj *)adt;
            push(vm, res);
            break;
        }

        case OP_ALLOC_TUPLE:
        {
            uint8_t size = READ_BYTE();
            ObjTuple *tuple = (ObjTuple *)allocateObject(sizeof(ObjTuple), VAL_TUPLE);
            tuple->length = size;
            tuple->elements = malloc(sizeof(CeraValue) * size);

            populate_seq_from_stack(vm, tuple->elements, size);

            CeraValue res;
            res.tag = VAL_TUPLE;
            res.as.obj = (Obj *)tuple;
            push(vm, res);
            break;
        }

        case OP_ALLOC_ARRAY:
        {
            uint8_t size = READ_BYTE();
            ObjArray *arr = newArray(size);

            populate_seq_from_stack(vm, arr->elements, size);

            CeraValue res;
            res.tag = VAL_ARRAY;
            res.as.obj = (Obj *)arr;
            push(vm, res);
            break;
        }

        case OP_ALLOC_ARRAY_LONG:
        {
            uint16_t size = READ_SHORT();
            ObjArray *arr = newArray(size);

            populate_seq_from_stack(vm, arr->elements, size);

            CeraValue res;
            res.tag = VAL_ARRAY;
            res.as.obj = (Obj *)arr;
            push(vm, res);
            break;
        }

        case OP_LIST_EMPTY:
        {
            CeraValue res;
            res.tag = VAL_LIST;
            res.as.obj = NULL;
            push(vm, res);
            break;
        }

        case OP_LIST_CONS:
        {
            CeraValue tail = pop(vm);
            CeraValue head = pop(vm);

            // Intercept char :: string (or char :: [])
            if (head.tag == VAL_CHAR && (tail.tag == VAL_STRING || (tail.tag == VAL_LIST && tail.as.obj == NULL)))
            {
                uint32_t tail_len = (tail.tag == VAL_STRING) ? ((ObjString *)tail.as.obj)->length : 0;
                char head_bytes[4];
                uint32_t head_len = utf8_encode(head.as.int_val, head_bytes);
                uint32_t new_len = tail_len + head_len;

                ObjString *new_str = (ObjString *)allocateObject(sizeof(ObjString), VAL_STRING);
                new_str->length = new_len;
                new_str->chars = malloc(new_len + 1);

                memcpy(new_str->chars, head_bytes, head_len); // Insert the prepended char
                if (tail_len > 0)
                {
                    memcpy(new_str->chars + head_len, ((ObjString *)tail.as.obj)->chars, tail_len);
                }
                new_str->chars[new_len] = '\0';

                release(tail);

                CeraValue res;
                res.tag = VAL_STRING;
                res.as.obj = (Obj *)new_str;
                push(vm, res);
            }
            else
            {
                ObjList *list = (ObjList *)allocateObject(sizeof(ObjList), VAL_LIST);

                list->head = head;
                list->tail = tail;

                CeraValue res;
                res.tag = VAL_LIST;
                res.as.obj = (Obj *)list;
                push(vm, res);
            }
            break;
        }

        case OP_JUMP_IF_NOT_TAG:
        {
            uint8_t expected_tag = READ_BYTE();
            uint16_t offset = READ_SHORT();
            CeraValue top = pop(vm);

            bool matches = false;

            if (top.tag == VAL_ADT && ((ObjADT *)top.as.obj)->adt_tag == expected_tag)
            {
                matches = true;
            }
            else if (top.tag == VAL_LIST && top.as.obj != NULL && expected_tag == 0x01)
            {
                matches = true;
            }
            else if (top.tag == VAL_LIST && top.as.obj == NULL && expected_tag == 0x00)
            {
                matches = true;
            }
            else if (top.tag == VAL_STRING)
            {
                ObjString *str = (ObjString *)top.as.obj;
                if (expected_tag == 0x01 && str->length > 0)
                    matches = true;
                else if (expected_tag == 0x00 && str->length == 0)
                    matches = true;
            }

            release(top);

            if (!matches)
            {
                frame->ip += offset;
            }
            break;
        }

        case OP_UNPACK_CON:
        {
            CeraValue val = pop(vm);
            ObjADT *adt = (ObjADT *)val.as.obj;
            CeraValue payload = adt->payload;

            retain(payload);
            release(val);

            push(vm, payload);
            break;
        }

        case OP_UNPACK_TUPLE:
        {
            CeraValue val = pop(vm);
            ObjTuple *tuple = (ObjTuple *)val.as.obj;

            // Push FORWARD: elements[0] takes the lowest index slot
            for (int i = 0; i < tuple->length; i++)
            {
                CeraValue elem = tuple->elements[i];
                retain(elem);
                push(vm, elem);
            }
            release(val);
            break;
        }

        case OP_UNPACK_LIST:
        {
            CeraValue val = pop(vm);

            if (val.tag == VAL_STRING)
            {
                ObjString *str = (ObjString *)val.as.obj;

                uint32_t head_len;
                CeraValue head;
                head.tag = VAL_CHAR;
                head.as.int_val = utf8_decode(str->chars, str->length, &head_len); // Slice the first character

                // Copy the remaining substring
                ObjString *tail_str = newStringOfLength(str->chars + head_len, str->length - head_len);

                CeraValue tail;
                tail.tag = VAL_STRING;
                tail.as.obj = (Obj *)tail_str;

                release(val);

                push(vm, head);
                push(vm, tail);
            }
            else
            {
                ObjList *list = (ObjList *)val.as.obj;

                CeraValue head = list->head;
                CeraValue tail = list->tail;

                retain(head);
                retain(tail);
                release(val);

                push(vm, head);
                push(vm, tail);
            }
            break;
        }

        case OP_UNPACK_ARRAY:
        {
            CeraValue val = pop(vm);
            ObjArray *arr = (ObjArray *)val.as.obj;

            for (int i = 0; i < arr->length; i++)
            {
                CeraValue elem = arr->elements[i];
                retain(elem);
                push(vm, elem);
            }
            release(val);
            break;
        }

        case OP_JUMP_IF_NOT_LIST_EMPTY:
        {
            uint16_t offset = READ_SHORT();
            CeraValue top = pop(vm);

            bool matches = false;

            if (top.tag == VAL_LIST && top.as.obj == NULL)
            {
                matches = true;
            }

            else if (top.tag == VAL_STRING && ((ObjString *)top.as.obj)->length == 0)
            {
                matches = true;
            }

            release(top);

            if (!matches)
            {
                frame->ip += offset;
            }
            break;
        }

        case OP_JUMP_IF_NOT_ARRAY_LENGTH:
        {
            uint16_t expected_len = READ_SHORT();
            uint16_t offset = READ_SHORT();
            CeraValue top = pop(vm);

            bool matches = false;

            if (top.tag == VAL_ARRAY && ((ObjArray *)top.as.obj)->length == expected_len)
            {
                matches = true;
            }

            release(top);

            if (!matches)
            {
                frame->ip += offset;
            }
            break;
        }

        case OP_CALL_FFI:
        {
            uint8_t arg_count = READ_BYTE();
            uint16_t lib_idx = READ_SHORT();
            uint16_t func_idx = READ_SHORT();
            uint8_t return_tag = READ_BYTE();

            CeraValue lib_val = active_function->constants[lib_idx];
            CeraValue func_val = active_function->constants[func_idx];

            ObjString *lib_str = (ObjString *)lib_val.as.obj;
            ObjString *func_str = (ObjString *)func_val.as.obj;

            char full_lib_name[256];

            // extension is optional
            char *ext = strrchr(lib_str->chars, '.');
            bool has_extension = (ext && strcmp(ext, LIB_EXTENSION) == 0) || strstr(lib_str->chars, LIB_EXTENSION ".");
            snprintf(full_lib_name, sizeof(full_lib_name), "%s%s", lib_str->chars, has_extension ? "" : LIB_EXTENSION);

            void *handle = dlopen(full_lib_name, RTLD_NOW | RTLD_GLOBAL);
            if (!handle)
            {
                RUNTIME_ERROR(vm, "FFI Fatal: Failed to load library '%s'. OS Error: %s", full_lib_name, dlerror());
            }

            void *func_ptr = dlsym(handle, func_str->chars);
            if (!func_ptr)
            {
                RUNTIME_ERROR(vm, "FFI Fatal: Failed to locate symbol '%s' in '%s'.", func_str->chars, full_lib_name);
            }

            ffi_type **arg_types = NULL;
            void **arg_values = NULL;

            union ffi_data
            {
                uint64_t i;
                double d;
                void *p;
            };
            union ffi_data *arg_data = NULL;

            if (arg_count > 0)
            {
                arg_types = malloc(sizeof(ffi_type *) * arg_count);
                arg_values = malloc(sizeof(void *) * arg_count);
                arg_data = malloc(sizeof(union ffi_data) * arg_count);
            }

            void *allocs_to_free[255];
            int alloc_count = 0;

            for (int i = 0; i < arg_count; i++)
            {
                CeraValue val = PEEK(arg_count - 1 - i);

                if (val.tag == VAL_STRING || val.tag == VAL_LIST)
                {
                    char *c_str = flatten_char_list(val, NULL);
                    arg_data[i].p = c_str;
                    arg_types[i] = &ffi_type_pointer;
                    arg_values[i] = &arg_data[i].p;
                    allocs_to_free[alloc_count++] = c_str;
                }
                else if (val.tag == VAL_ARRAY)
                {
                    ObjArray *arr = (ObjArray *)val.as.obj;
                    int64_t *c_array = malloc(sizeof(int64_t) * arr->length);

                    for (int j = 0; j < arr->length; j++)
                    {
                        c_array[j] = (int64_t)arr->elements[j].as.int_val;
                    }

                    arg_data[i].p = c_array;
                    arg_types[i] = &ffi_type_pointer;
                    arg_values[i] = &arg_data[i].p;

                    allocs_to_free[alloc_count++] = c_array;
                }
                else if (val.tag == VAL_FLOAT)
                {
                    arg_data[i].d = val.as.float_val;
                    arg_types[i] = &ffi_type_double;
                    arg_values[i] = &arg_data[i].d;
                }
                else if (IS_OBJ(val))
                {
                    arg_data[i].p = (void *)val.as.obj;
                    arg_types[i] = &ffi_type_pointer;
                    arg_values[i] = &arg_data[i].p;
                }
                else
                {
                    arg_data[i].i = (uint64_t)val.as.int_val;
                    arg_types[i] = &ffi_type_sint64;
                    arg_values[i] = &arg_data[i].i;
                }
            }

            ffi_type *return_type = &ffi_type_sint64;
            if (return_tag == VAL_FLOAT) return_type = &ffi_type_double;
            else if (return_tag == VAL_BOOL) return_type = &ffi_type_uint8;
            else if (return_tag == VAL_CHAR) return_type = &ffi_type_uint32;
            else if (return_tag == VAL_UNIT) return_type = &ffi_type_void;
            else if (return_tag == VAL_STRING) return_type = &ffi_type_pointer;

            ffi_cif cif;

            if (ffi_prep_cif(&cif, FFI_DEFAULT_ABI, arg_count, return_type, arg_types) != FFI_OK)
            {
                RUNTIME_ERROR(vm, "FFI Fatal: ffi_prep_cif failed to initialize Call Interface Foundation.");
            }

            union ffi_data result = {0};
            ffi_call(&cif, FFI_FN(func_ptr), &result, arg_values);

            CeraValue res_val;
            res_val.tag = return_tag;
            if (return_tag == VAL_FLOAT) res_val.as.float_val = result.d;
            else if (return_tag == VAL_BOOL) res_val.as.int_val = (uint8_t)result.i != 0;
            else if (return_tag == VAL_CHAR) res_val.as.int_val = (uint32_t)result.i;
            else if (return_tag == VAL_UNIT) res_val.as.int_val = 0;
            else if (return_tag == VAL_STRING) res_val.as.obj = (Obj *)newString(result.p != NULL ? result.p : "");
            else res_val.as.int_val = (int64_t)result.i;

            for (int i = 0; i < arg_count; i++)
                release(pop(vm));

            for (int i = 0; i < alloc_count; i++)
                free(allocs_to_free[i]);
            if (arg_count > 0)
            {
                free(arg_types);
                free(arg_values);
                free(arg_data);
            }

            push(vm, res_val);

            break;
        }

        case OP_MATCH_FAIL:
            RUNTIME_ERROR(vm, "Pattern match exhaustiveness failure. Execution fell through all switch branches.");

        default:
            log_error("Fatal: Unknown opcode 0x%02X at offset %d", instruction, (int)(frame->ip - active_function->code - 1));
            return 1;
        }
    }
}

#undef READ_BYTE
#undef READ_SHORT
#undef READ_CONSTANT
#undef READ_CONSTANT_LONG
#undef PEEK
#undef BINARY_INT_OP
#undef BINARY_BOOL_OP
#undef EQUALITY_OP
#undef FUSED_EQUALITY_JUMP
#undef BINARY_NUM_OP