#include "runtime/sputnik_ext.h"
#include <stdlib.h>
#include <string.h>

SputnikStatus table_visit(SputnikCtx *cx, const SputnikValue *args, size_t argc, SputnikValue *out) {
  if(argc!=4)return sputnik_fault(cx,"ArgumentError","expected rows, keys, snapshot and callback");
  SputnikRowCursor cursor={0,0};size_t next=0;
  SputnikStatus status=sputnik_visit_rows(cx,args[0],args[1],args[2],args[3],&cursor,&next);
  if(status!=SPUTNIK_OK)return status;
  SputnikValue result[]={sputnik_make_int(cx,cursor.rows_read),sputnik_make_int(cx,(int64_t)next)};
  *out=sputnik_make_list(cx,result,2);return SPUTNIK_OK;
}

SputnikStatus table_make(SputnikCtx *cx, const SputnikValue *args, size_t argc, SputnikValue *out) {
  int64_t mode;
  if(argc!=1 || !sputnik_as_int(cx,args[0],&mode))return sputnik_fault(cx,"TypeError","expected mode");
  char first[]="abc";
  const SputnikStrView fields[]={{first,3},{"a\0b",3},{"\xd1\x8f",2},{NULL,0}};
  const size_t ends[]={2,2,4};
  if(mode==0){
    *out=sputnik_make_str_table(cx,fields,4,ends,3);
    memset(first,'x',3);
  } else if(mode==1){
    const size_t bad[]={3,2,4};*out=sputnik_make_str_table(cx,fields,4,bad,3);
  } else if(mode==2){
    *out=sputnik_make_str_table(cx,fields,4,ends,1);
  } else if(mode==3){
    const SputnikStrView bad[]={{NULL,1}};const size_t end=1;*out=sputnik_make_str_table(cx,bad,1,&end,1);
  } else if(mode==4){
    *out=sputnik_make_str_table(cx,NULL,4,ends,3);
  } else if(mode==5){
    *out=sputnik_make_str_table(cx,NULL,0,NULL,0);
  } else if(mode==6){
    const size_t many=4096;
    SputnikStrView *values=malloc(sizeof(*values)*many);
    size_t *offsets=malloc(sizeof(*offsets)*many);
    if(!values || !offsets){free(values);free(offsets);return sputnik_fault(cx,"NativeError","allocation failed");}
    for(size_t i=0;i<many;++i){values[i].ptr=first;values[i].len=3;offsets[i]=i+1;}
    *out=sputnik_make_str_table(cx,values,many,offsets,many);
    memset(first,'x',3);free(values);free(offsets);
  } else if(mode==7){
    const size_t bad[]={5};*out=sputnik_make_str_table(cx,fields,4,bad,1);
  } else if (mode == 8) {
    enum { rows = 101, width = 48 };
    char input[rows][width];
    SputnikStrView distinct[rows];
    size_t offsets[rows];
    for (size_t i = 0; i < rows; ++i) {
      memset(input[i], 'a' + (int)(i % 26), width);
      input[i][1] = '\0';
      distinct[i] = (SputnikStrView){input[i], width};
      offsets[i] = i + 1;
    }
    *out = sputnik_make_str_table(cx, distinct, rows, offsets, rows);
    memset(input, '?', sizeof(input));
  } else return sputnik_fault(cx,"ArgumentError","invalid mode");
  return *out ? SPUTNIK_OK : SPUTNIK_ERR;
}
