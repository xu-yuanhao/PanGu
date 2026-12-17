/* Pi d5b3de22, shared by Mistral and OpenAI-compatible transports. */
#include "chat-internal.h"

/* constrained-sampling.ts makeJsonSchemaNodeStrict. Core's explicit true
 * requests strict sampling; reject unsupported shapes before transmission. */
static int nullable(yyjson_mut_val *v, unsigned depth) {
  if (depth>128) return 0;
  yyjson_mut_val *type=yyjson_mut_obj_get(v,"type"), *x;
  if (yyjson_mut_equals_str(type,"null") || yyjson_mut_is_null(yyjson_mut_obj_get(v,"const"))) return 1;
  size_t i,n;
  yyjson_mut_arr_foreach(type,i,n,x)
    if (yyjson_mut_equals_str(x,"null")) return 1;
  yyjson_mut_val *values=yyjson_mut_obj_get(v,"enum");
  yyjson_mut_arr_foreach(values,i,n,x)
    if (yyjson_mut_is_null(x)) return 1;
  yyjson_mut_val *any=yyjson_mut_obj_get(v,"anyOf");
  yyjson_mut_arr_foreach(any,i,n,x)
    if (nullable(x,depth+1)) return 1;
  return 0;
}
static int strict_node(yyjson_mut_doc *d, yyjson_mut_val *v, unsigned depth) {
  if (depth>128 || !yyjson_mut_is_obj(v)) return 0;
  static const char *const unsupported[]={"$ref","$defs","definitions","allOf","oneOf",
    "patternProperties","dependentSchemas","dependencies","unevaluatedProperties","propertyNames",
    "contains","prefixItems","not","if","then","else"};
  for (size_t j=0; j<sizeof(unsupported)/sizeof(*unsupported); ++j)
    if (yyjson_mut_obj_get(v,unsupported[j])) return 0;
  yyjson_mut_val *any=yyjson_mut_obj_get(v,"anyOf"), *x,*key;
  size_t i,n;
  if (any && !yyjson_mut_arr_size(any)) return 0;
  yyjson_mut_arr_foreach(any,i,n,x) {
    yyjson_mut_val *type=yyjson_mut_obj_get(x,"type");
    if (yyjson_mut_equals_str(type,"object") || yyjson_mut_equals_str(type,"array") ||
        yyjson_mut_obj_get(x,"items") || !strict_node(d,x,depth+1)) return 0;
  }
  yyjson_mut_val *items=yyjson_mut_obj_get(v,"items");
  if (items && !strict_node(d,items,depth+1)) return 0;
  yyjson_mut_val *props=yyjson_mut_obj_get(v,"properties");
  if (!yyjson_mut_equals_str(yyjson_mut_obj_get(v,"type"),"object")) return depth && !props;
  yyjson_mut_val *extra=yyjson_mut_obj_get(v,"additionalProperties");
  yyjson_mut_val *req=yyjson_mut_obj_get(v,"required"), *all=yyjson_mut_arr(d);
  if (!all || (props && !yyjson_mut_is_obj(props)) || (req && !yyjson_mut_is_arr(req)) ||
      (extra && !yyjson_mut_is_false(extra))) return 0;
  yyjson_mut_arr_foreach(req,i,n,x)
    if (!yyjson_mut_is_str(x) || !yyjson_mut_obj_getn(props,yyjson_mut_get_str(x),yyjson_mut_get_len(x))) return 0;
  yyjson_mut_val *updated=yyjson_mut_obj(d);
  if (!updated) return 0;
  yyjson_mut_obj_foreach(props,i,n,key,x) {
    size_t j,m;
    yyjson_mut_val *r;
    int required=0;
    yyjson_mut_arr_foreach(req,j,m,r)
      if (yyjson_mut_equals(r,key)) required=1;
    if (!strict_node(d,x,depth+1) || !yyjson_mut_arr_append(all,yyjson_mut_val_mut_copy(d,key))) return 0;
    yyjson_mut_val *value=yyjson_mut_val_mut_copy(d,x);
    if (!value) return 0;
    if (!required && !nullable(x,depth+1)) {
      yyjson_mut_val *wrapper=yyjson_mut_obj(d), *choices=yyjson_mut_obj_add_arr(d,wrapper,"anyOf");
      if (!choices || !yyjson_mut_arr_append(choices,value) ||
          !yyjson_mut_obj_add_str(d,yyjson_mut_arr_add_obj(d,choices),"type","null")) return 0;
      value=wrapper;
    }
    if (!yyjson_mut_obj_add(updated,yyjson_mut_val_mut_copy(d,key),value)) return 0;
  }
  return yyjson_mut_obj_put(v,yyjson_mut_str(d,"properties"),updated) &&
         yyjson_mut_obj_put(v,yyjson_mut_str(d,"required"),all) &&
         (extra || yyjson_mut_obj_add_bool(d,v,"additionalProperties",false));
}
int pg_chat_schema(yyjson_mut_doc *d, yyjson_mut_val *fn, yyjson_mut_val *schema, int strict) {
  return (!strict || strict_node(d,schema,0)) && yyjson_mut_obj_add_bool(d,fn,"strict",strict) &&
         yyjson_mut_obj_add_val(d,fn,"parameters",schema);
}
