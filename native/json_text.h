#pragma once
#include <cstdarg>
#include <cstdio>
// One JSON object built section by section. A section that no longer fits is left out whole, so
// the text always stays valid.
template<size_t Size>class JsonText {
 char text[Size];size_t length=1;
public:
 JsonText(){text[0]='{';text[1]=0;}
 void Add(const char*format,...){
  const size_t start=length>1?length+1:length;
  va_list arguments;va_start(arguments,format);
  const int written=std::vsnprintf(text+start,Size-start-3,format,arguments);
  va_end(arguments);
  if(written<=0||size_t(written)>=Size-start-3){text[length]=0;return;}
  if(start>length)text[length]=',';
  length=start+size_t(written);
 }
 const char*Finish(){text[length]='}';text[length+1]='\n';text[length+2]=0;return text;}
 size_t FinishedLength()const{return length+2;}
};
