#include <stdlib.h>
#include <string.h>
#include "memory.h"
#include "logger.h"

_Thread_local ThreadArena* current_arena = NULL;

void retain(CeraValue value) { 
    if (IS_OBJ(value) && AS_OBJ(value) != NULL) {
        if (AS_OBJ(value)->is_pinned) return; 
        AS_OBJ(value)->ref_count++; 
    }
}

void release(CeraValue value) { 
    if (IS_OBJ(value) && AS_OBJ(value) != NULL) {
        Obj* obj = AS_OBJ(value);
        if (obj->is_pinned) return; 
        obj->ref_count--;
        if (obj->ref_count == 0) {
            freeObject(obj);
        }
    }
}

#define FREE_DEPTH_MAX 1000

static _Thread_local int free_depth = 0;
static _Thread_local Obj** pending_frees = NULL; // too deep to free recursively
static _Thread_local int pending_count = 0;
static _Thread_local int pending_capacity = 0;

void freeObject(Obj* obj) {
    if (free_depth == FREE_DEPTH_MAX) {
        if (pending_count == pending_capacity) {
            pending_capacity = (pending_capacity == 0) ? 64 : pending_capacity * 2;
            pending_frees = realloc(pending_frees, sizeof(Obj*) * pending_capacity);
        }
        pending_frees[pending_count++] = obj;
        return;
    }
    free_depth++;

    log_detail("Freeing heap object (Type: %d)", obj->type); 
    switch (obj -> type) {
        case VAL_STRING: {
            ObjString* string = (ObjString*)obj;
            free(string -> chars); 
            if (!obj->is_arena) free(string); 
            break;
        }
        case VAL_TUPLE: case VAL_ARRAY: {
            ObjTuple* seq = (ObjTuple*)obj;
            for (int i = 0; i < seq -> length; i++) {
                release(seq -> elements[i]);
            }
            free(seq -> elements);
            if (!obj->is_arena) free(seq); 
            break;
        }
        case VAL_ADT: {
            ObjADT* adt = (ObjADT*) obj;
            release(adt -> payload);
            if (!obj->is_arena) free(adt); 
            break;
        }
        case VAL_LIST: {
            ObjList* lst = (ObjList*)obj;
            release(lst -> head);
            release(lst -> tail);
            if (!obj->is_arena) free(lst); 
            break;
        }
        case VAL_CLOSURE: { 
            ObjClosure* closure = (ObjClosure*)obj;
            for (int i = 0; i < closure -> upvalue_count; i++) {
                ObjUpvalue* upvalue = closure->upvalues[i];                
                if (upvalue->header.is_pinned) continue;
                upvalue->header.ref_count--;
                
                if (upvalue->header.ref_count == 0) {
                    release(upvalue->closed_value); 
                    free(upvalue);                  
                }
            }
            free(closure->upvalues);
            if (!obj->is_arena) free(closure); 
            break;
        }
    }

    if (free_depth == 1 && pending_capacity > 0) {
        while (pending_count > 0) freeObject(pending_frees[--pending_count]);
        free(pending_frees);
        pending_frees = NULL;
        pending_capacity = 0;
    }
    free_depth--;
}

Obj* allocateObject(size_t size, uint8_t type) {
    log_detail("Allocating heap object (Type: %d, Size: %zu bytes)", type, size); 
    
    Obj* obj;    
    uint8_t in_arena = 0;

    if (current_arena != NULL) {
        size_t aligned_size = (size + 7) & ~7; 
        
        if (current_arena->current + aligned_size > current_arena->base + current_arena->capacity) {
            log_error("Fatal: Thread-local arena out of memory!");
            exit(1);
        }
        
        obj = (Obj*)current_arena->current;
        current_arena->current += aligned_size;
        in_arena = 1; 
    } else {
        obj = (Obj*)malloc(size);
        if (obj == NULL) {
            log_error("Fatal: Out of memory!");
            exit(1);
        }
    }
    
    obj->type = type;
    obj->ref_count = 1;
    obj->is_arena = in_arena; 
    obj->is_pinned = 0;

    return obj;
}

ObjClosure* newClosure(int function_index, uint8_t arity, uint8_t upvalue_count) {
    ObjClosure* closure = (ObjClosure*)allocateObject(sizeof(ObjClosure), VAL_CLOSURE);

    closure -> function_index = function_index;
    closure -> arity = arity;
    closure -> upvalue_count = upvalue_count;

    if (upvalue_count > 0) {
        closure->upvalues = malloc(sizeof(ObjUpvalue*) * upvalue_count);
        for (int i = 0; i < upvalue_count; i++) {
            closure->upvalues[i] = NULL;
        }
    } else {
        closure->upvalues = NULL;
    }
    
    return closure;
}

ObjString* newString(const char* text) {
    return newStringOfLength(text, strlen(text));
}

ObjString* newStringOfLength(const char* text, uint32_t length) {
    ObjString* string = (ObjString*)allocateObject(sizeof(ObjString), VAL_STRING);
    
    string->length = length;
    string->chars = malloc(length + 1); // +1 for the null terminator
    memcpy(string->chars, text, length);
    string->chars[length] = '\0';
    
    return string;
}

// Invalid bytes decode to 0xDC00 + byte, and encode back to the same byte
#define RAW_BYTE_BASE 0xDC00

uint32_t utf8_decode(const char* text, uint32_t length, uint32_t* size) {
    const uint8_t* bytes = (const uint8_t*)text;
    *size = 1;
    if (bytes[0] < 0x80) return bytes[0];

    uint32_t count = (bytes[0] >= 0xF0) ? 4 : (bytes[0] >= 0xE0) ? 3 : 2;
    static const uint32_t smallest[] = {0, 0, 0x80, 0x800, 0x10000};
    if (bytes[0] < 0xC0 || bytes[0] > 0xF7 || count > length) return RAW_BYTE_BASE + bytes[0];

    uint32_t code_point = bytes[0] & (0x7F >> count);
    for (uint32_t i = 1; i < count; i++) {
        if ((bytes[i] & 0xC0) != 0x80) return RAW_BYTE_BASE + bytes[0];
        code_point = (code_point << 6) | (bytes[i] & 0x3F);
    }

    if (code_point < smallest[count] || code_point > 0x10FFFF || (code_point >= 0xD800 && code_point <= 0xDFFF))
        return RAW_BYTE_BASE + bytes[0];

    *size = count;
    return code_point;
}

uint32_t utf8_encode(int64_t code_point, char* buffer) {
    if (code_point >= RAW_BYTE_BASE + 0x80 && code_point <= RAW_BYTE_BASE + 0xFF) {
        buffer[0] = (char)(code_point - RAW_BYTE_BASE);
        return 1;
    }
    if (code_point < 0 || code_point > 0x10FFFF || (code_point >= 0xD800 && code_point <= 0xDFFF))
        code_point = 0xFFFD; // invalid

    if (code_point < 0x80) {
        buffer[0] = (char)code_point;
        return 1;
    }

    uint32_t count = (code_point < 0x800) ? 2 : (code_point < 0x10000) ? 3 : 4;
    for (uint32_t i = count - 1; i > 0; i--) {
        buffer[i] = (char)(0x80 | (code_point & 0x3F));
        code_point >>= 6;
    }
    buffer[0] = (char)((0xF00 >> count) | code_point);
    return count;
}

ObjArray* newArray(int length) {
    ObjArray* array = (ObjArray*)allocateObject(sizeof(ObjArray), VAL_ARRAY);
    
    array->length = length;
    
    if (length > 0) {
        array->elements = malloc(sizeof(CeraValue) * length);
    } else {
        array->elements = NULL;
    }
    
    return array;
}

ObjADT* newOption(bool is_some, CeraValue payload) {
    ObjADT* adt = (ObjADT*)allocateObject(sizeof(ObjADT), VAL_ADT);
    // 0x03 is the compiler's 'Some' tag, 0x02 is 'None'
    adt->adt_tag = is_some ? 0x03 : 0x02; 
    adt->payload = payload;
    return adt;
}

ObjADT* newResult(bool is_ok, CeraValue payload) {
    ObjADT* adt = (ObjADT*)allocateObject(sizeof(ObjADT), VAL_ADT);
    // 0x05 is the compiler's 'Ok' tag, 0x04 is 'Error'
    adt->adt_tag = is_ok ? 0x05 : 0x04; 
    adt->payload = payload;
    return adt;
}
