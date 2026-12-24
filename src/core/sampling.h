#ifndef PANGU_CORE_SAMPLING_INTERNAL_H
#define PANGU_CORE_SAMPLING_INTERNAL_H

#include <pangu/core/core.h>


static inline int pangu_sampling_valid(pangu_sampling_config s) {
    if ((unsigned)s.kind > PANGU_SAMPLING_GRAMMAR) return 0;
    if ((s.openai_lark.data != NULL) != (s.openai_lark.len != 0) ||
        (s.openai_regex.data != NULL) != (s.openai_regex.len != 0)) return 0;
    return (s.kind == PANGU_SAMPLING_GRAMMAR) ==
           (s.openai_lark.len != 0 || s.openai_regex.len != 0);
}

#ifndef PANGU_CORE_TEXT_ONLY
#include "yyjson.h"
static inline yyjson_mut_val *pangu_sampling_json(yyjson_mut_doc *d, pangu_sampling_config s) {
    yyjson_mut_val *obj = yyjson_mut_obj(d);
    if (!obj) return NULL;
    if (s.kind == PANGU_SAMPLING_GRAMMAR) {
        yyjson_mut_val *variants = yyjson_mut_obj(d);
        if (!variants || !yyjson_mut_obj_add_str(d, obj, "type", "grammar") ||
            (s.openai_lark.len && !yyjson_mut_obj_add_strncpy(d, variants, "openai_lark",
                s.openai_lark.data, s.openai_lark.len)) ||
            (s.openai_regex.len && !yyjson_mut_obj_add_strncpy(d, variants, "openai_regex",
                s.openai_regex.data, s.openai_regex.len)) ||
            !yyjson_mut_obj_add_val(d, obj, "variants", variants)) return NULL;
    } else if (!yyjson_mut_obj_add_str(d, obj, "type", "json_schema") ||
               !yyjson_mut_obj_add_str(d, obj, "strict",
                 s.kind == PANGU_SAMPLING_JSON_SCHEMA_REQUIRE ? "require" : "prefer")) return NULL;
    return obj;
}

/* The storage call site keeps its legacy boolean fields and only adds this
 * optional structured field. json owns the slices until Core copies them. */
static inline int pangu_sampling_read(yyjson_val *json, pangu_sampling_config *s) {
    if (!yyjson_is_obj(json)) return 0;
    yyjson_val *type = yyjson_obj_get(json, "type");
    if (yyjson_equals_str(type, "json_schema")) {
        yyjson_val *strict = yyjson_obj_get(json, "strict");
        if (yyjson_equals_str(strict, "prefer")) s->kind = PANGU_SAMPLING_JSON_SCHEMA_PREFER;
        else if (yyjson_equals_str(strict, "require")) s->kind = PANGU_SAMPLING_JSON_SCHEMA_REQUIRE;
        else return 0;
    } else if (yyjson_equals_str(type, "grammar")) {
        yyjson_val *variants = yyjson_obj_get(json, "variants");
        if (!yyjson_is_obj(variants)) return 0;
        yyjson_val *lark = yyjson_obj_get(variants, "openai_lark");
        yyjson_val *regex = yyjson_obj_get(variants, "openai_regex");
        if ((lark && !yyjson_is_str(lark)) || (regex && !yyjson_is_str(regex))) return 0;
        if (lark) s->openai_lark = (pangu_slice){yyjson_get_str(lark), yyjson_get_len(lark)};
        if (regex) s->openai_regex = (pangu_slice){yyjson_get_str(regex), yyjson_get_len(regex)};
        s->kind = PANGU_SAMPLING_GRAMMAR;
    } else return 0;
    return pangu_sampling_valid(*s);
}
#endif
#endif
