#include <windows.h>
int main(){HEAP_OPTIMIZE_RESOURCES_INFORMATION o{HEAP_OPTIMIZE_RESOURCES_CURRENT_VERSION,0};return HeapSetInformation(nullptr,HeapOptimizeResources,&o,sizeof(o))?0:(int)GetLastError();}
