#include "app/app.h"
#include "core/log.h"
#include "image_symbols.h"
#include <SDL3/SDL.h>
#include <sys/utsname.h>
#include <sys/sysinfo.h>
#include <fstream>
#include <thread>
namespace app {
void LogSystem(){
    utsname os{};uname(&os);struct sysinfo memory{};sysinfo(&memory);
    LOGR("%ls (%s), native Linux",kGame.title,IMAGE_XEX);
    LOGR("Path: %s",ExeDir().c_str());LOGR("OS: %s %s %s",os.sysname,os.release,os.machine);
    std::ifstream cpu("/proc/cpuinfo");std::string line;
    while(std::getline(cpu,line))if(line.rfind("model name",0)==0){LOGR("CPU: %s (%u threads)",line.c_str(),std::thread::hardware_concurrency());break;}
    LOGR("RAM: %.1f GB",double(memory.totalram)*memory.mem_unit/1073741824.0);
    LOGR("SDL video: %s",SDL_GetCurrentVideoDriver()?SDL_GetCurrentVideoDriver():"unavailable");
    auto mode=Desktop();LOGR("Desktop: %ux%u",mode.width,mode.height);LogSettings();
}
}
