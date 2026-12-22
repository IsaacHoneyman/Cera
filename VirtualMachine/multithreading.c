#include "multithreading.h"
#include "memory.h"
#include "logger.h"
#include "vm.h"
#include <string.h>
#include <stdlib.h>

atomic_int global_active_threads = 0;
int max_system_threads = 0;

typedef struct
{
    CeraValue *dest;
    CeraValue val;
} MigrateTask;

typedef struct
{
    MigrateTask *tasks;
    int count;
    int capacity;
} MigrateQueue;

static void queue_migration(MigrateQueue *queue, CeraValue *dest, CeraValue val)
{
    *dest = val;
    if (!IS_OBJ(val) || val.as.obj == NULL || val.as.obj->is_pinned == PINNED_FOREVER)
        return;

    // owned by the calling thread, may be freed once unpinned
    if (!val.as.obj->is_arena && !val.as.obj->is_pinned)
    {
        retain(val);
        return;
    }

    if (queue->count == queue->capacity)
    {
        queue->capacity = (queue->capacity == 0) ? 16 : queue->capacity * 2;
        queue->tasks = realloc(queue->tasks, sizeof(MigrateTask) * queue->capacity);
    }
    queue->tasks[queue->count].dest = dest;
    queue->tasks[queue->count++].val = val;
}

CeraValue migrate_value(CeraValue val)
{
    CeraValue result;
    MigrateQueue queue = {NULL, 0, 0};
    queue_migration(&queue, &result, val);

    while (queue.count > 0)
    {
        MigrateTask task = queue.tasks[--queue.count];
        Obj *obj = task.val.as.obj;

        switch (obj->type)
        {
        case VAL_STRING:
        {
            ObjString *old_str = (ObjString *)obj;
            task.dest->as.obj = (Obj *)newStringOfLength(old_str->chars, old_str->length);
            break;
        }
        case VAL_TUPLE:
        case VAL_ARRAY:
        {
            ObjTuple *old_seq = (ObjTuple *)obj;
            ObjTuple *new_seq = (ObjTuple *)allocateObject(sizeof(ObjTuple), obj->type);
            new_seq->length = old_seq->length;
            new_seq->elements = malloc(sizeof(CeraValue) * new_seq->length);

            for (int i = 0; i < new_seq->length; i++)
                queue_migration(&queue, &new_seq->elements[i], old_seq->elements[i]);

            task.dest->as.obj = (Obj *)new_seq;
            break;
        }
        case VAL_ADT:
        {
            ObjADT *old_adt = (ObjADT *)obj;
            ObjADT *new_adt = (ObjADT *)allocateObject(sizeof(ObjADT), VAL_ADT);
            new_adt->adt_tag = old_adt->adt_tag;
            queue_migration(&queue, &new_adt->payload, old_adt->payload);

            task.dest->as.obj = (Obj *)new_adt;
            break;
        }
        case VAL_LIST:
        {
            ObjList *old_lst = (ObjList *)obj;
            ObjList *new_lst = (ObjList *)allocateObject(sizeof(ObjList), VAL_LIST);
            queue_migration(&queue, &new_lst->head, old_lst->head);
            queue_migration(&queue, &new_lst->tail, old_lst->tail);

            task.dest->as.obj = (Obj *)new_lst;
            break;
        }
        case VAL_CLOSURE:
        {
            ObjClosure *old_closure = (ObjClosure *)obj;
            ObjClosure *new_closure = newClosure(old_closure->function_index, old_closure->arity, old_closure->upvalue_count);

            for (int i = 0; i < new_closure->upvalue_count; i++)
            {
                ObjUpvalue *upvalue = calloc(1, sizeof(ObjUpvalue));
                upvalue->header.ref_count = 1;
                upvalue->location = &upvalue->closed_value;
                new_closure->upvalues[i] = upvalue;
                queue_migration(&queue, &upvalue->closed_value, *old_closure->upvalues[i]->location);
            }

            task.dest->as.obj = (Obj *)new_closure;
            break;
        }
        }
    }

    free(queue.tasks);
    return result;
}

static VM *start_worker(ThreadArena **arena_ptr, Module *active_module, uint16_t thread_depth)
{
    current_arena = malloc(sizeof(ThreadArena));
    current_arena->capacity = 256 * 1024 * 1024;
    current_arena->base = malloc(current_arena->capacity);
    current_arena->current = current_arena->base;
    *arena_ptr = current_arena;

    VM *local_vm = malloc(sizeof(VM));
    if (current_arena->base == NULL || local_vm == NULL)
    {
        log_error("Fatal: Not enough memory to start a worker thread!");
        exit(1);
    }

    local_vm->stack_top = local_vm->stack;
    local_vm->frame_count = 0;
    local_vm->active_module = active_module;
    local_vm->open_upvalues = NULL;
    local_vm->thread_depth = thread_depth;
    return local_vm;
}

static CeraValue run_closure(VM *local_vm, ObjClosure *closure, CeraValue arg)
{
    ThreadArena *arena = current_arena;

    CeraValue closure_val;
    closure_val.tag = VAL_CLOSURE;
    closure_val.as.obj = (Obj *)closure;

    push(local_vm, closure_val);
    push(local_vm, arg);

    if (call_function(local_vm, closure, 1) != 0 || runVM(local_vm) != 0)
    {
        log_error("Virtual Machine terminated");
        exit(1);
    }

    CeraValue arena_res = pop(local_vm);

    current_arena = NULL;
    CeraValue permanent_res = migrate_value(arena_res);
    release(arena_res);

    current_arena = arena;
    current_arena->current = current_arena->base;
    return permanent_res;
}

void *run_worker(void *arg)
{
    WorkerState *state = (WorkerState *)arg;
    VM *local_vm = start_worker(&state->arena_ptr, state->active_module, state->thread_depth);

    ObjList *current_node = state->chunk_head;

    for (int i = 0; i < state->chunk_size; i++)
    {
        CeraValue permanent_res = run_closure(local_vm, state->mapped_func, current_node->head);

        current_arena = NULL;
        ObjList *res_node = (ObjList *)allocateObject(sizeof(ObjList), VAL_LIST);
        current_arena = state->arena_ptr;

        res_node->head = permanent_res;
        res_node->tail.tag = VAL_LIST;
        res_node->tail.as.obj = NULL;

        if (state->result_list.as.obj == NULL)
        {
            state->result_list.tag = VAL_LIST;
            state->result_list.as.obj = (Obj *)res_node;
        }
        else
        {
            state->result_tail->tag = VAL_LIST;
            state->result_tail->as.obj = (Obj *)res_node;
        }
        state->result_tail = &res_node->tail;

        current_node = (ObjList *)current_node->tail.as.obj;
    }

    free(local_vm);
    return NULL;
}

void *run_pool_worker(void *arg)
{
    PoolWorkerState *state = (PoolWorkerState *)arg;
    PoolSharedState *shared = state->shared;
    VM *local_vm = start_worker(&state->arena_ptr, shared->active_module, state->thread_depth);

    while (1)
    {
        int task_idx = atomic_fetch_add(&shared->task_counter, 1);
        
        if (task_idx >= shared->total_tasks) break;

        shared->result_array[task_idx] = run_closure(local_vm, shared->mapped_func, shared->input_array[task_idx]);
    }

    free(local_vm);
    return NULL;
}

void *run_invoke_worker(void *arg)
{
    InvokeWorkerState *state = (InvokeWorkerState *)arg;
    VM *local_vm = start_worker(&state->arena_ptr, state->active_module, state->thread_depth);

    CeraValue unit_val;
    unit_val.tag = VAL_UNIT;
    unit_val.as.int_val = 0;

    state->result = run_closure(local_vm, state->func, unit_val);

    free(local_vm);
    return NULL;
}

void *run_fold_worker(void *arg)
{
    FoldWorkerState *state = (FoldWorkerState *)arg;
    VM *local_vm = start_worker(&state->arena_ptr, state->active_module, state->thread_depth);

    CeraValue acc = state->init_val;
    retain(acc);

    ObjList *current_node = state->chunk_head;

    for (int i = 0; i < state->chunk_size; i++)
    {
        ObjTuple *pair = (ObjTuple *)allocateObject(sizeof(ObjTuple), VAL_TUPLE);
        pair->length = 2;
        pair->elements = malloc(sizeof(CeraValue) * 2);
        pair->elements[0] = acc;
        pair->elements[1] = current_node->head;
        retain(current_node->head);

        CeraValue tuple_val;
        tuple_val.tag = VAL_TUPLE;
        tuple_val.as.obj = (Obj *)pair;

        acc = run_closure(local_vm, state->func, tuple_val);

        current_node = (ObjList *)current_node->tail.as.obj;
    }

    current_arena = NULL;
    state->result = migrate_value(acc);
    release(acc);

    free(local_vm);
    return NULL;
}

// Objects at any other level were pinned by a parent thread, or are constants
static void change_pin(CeraValue root, uint16_t from, uint16_t to)
{
    int count = 1, capacity = 64;
    CeraValue *stack = malloc(sizeof(CeraValue) * capacity);
    stack[0] = root;

    while (count > 0)
    {
        CeraValue val = stack[--count];
        if (!IS_OBJ(val) || val.as.obj == NULL || val.as.obj->is_pinned != from)
            continue;

        Obj *obj = val.as.obj;
        obj->is_pinned = to;

        int children = (obj->type == VAL_TUPLE || obj->type == VAL_ARRAY) ? ((ObjTuple *)obj)->length
                       : (obj->type == VAL_CLOSURE)                      ? ((ObjClosure *)obj)->upvalue_count
                                                                         : 2;
        if (count + children > capacity)
        {
            capacity = (count + children) * 2;
            stack = realloc(stack, sizeof(CeraValue) * capacity);
        }

        switch (obj->type)
        {
        case VAL_TUPLE:
        case VAL_ARRAY:
        {
            for (int i = 0; i < children; i++)
                stack[count++] = ((ObjTuple *)obj)->elements[i];
            break;
        }
        case VAL_ADT:
        {
            stack[count++] = ((ObjADT *)obj)->payload;
            break;
        }
        case VAL_LIST:
        {
            stack[count++] = ((ObjList *)obj)->head;
            stack[count++] = ((ObjList *)obj)->tail;
            break;
        }
        case VAL_CLOSURE:
        {
            for (int i = 0; i < children; i++)
            {
                ObjUpvalue *upvalue = ((ObjClosure *)obj)->upvalues[i];
                if (upvalue->header.is_pinned == from)
                    upvalue->header.is_pinned = to;
                stack[count++] = *upvalue->location;
            }
            break;
        }
        }
    }

    free(stack);
}

void pin_value(CeraValue val, uint16_t thread_depth)
{
    change_pin(val, 0, thread_depth);
}

void unpin_value(CeraValue val, uint16_t thread_depth)
{
    change_pin(val, thread_depth, 0);
}
