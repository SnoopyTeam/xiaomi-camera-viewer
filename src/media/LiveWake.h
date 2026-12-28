#pragma once
#include <windows.h>
namespace xv {
// One notification per batch. Only the UI thread resets the event, just
// before it consumes the workers' pending frames.
struct LiveWake {
    HANDLE event=CreateEventW(nullptr,TRUE,FALSE,nullptr);
    LiveWake()=default;
    LiveWake(const LiveWake&)=delete;
    ~LiveWake(){ if(event) CloseHandle(event); }
    void begin() const { if(event) ResetEvent(event); }
    void signal() const { if(event) SetEvent(event); }
    void waitIfIdle(DWORD ms) const {
        if(event) MsgWaitForMultipleObjectsEx(1,&event,ms,QS_ALLINPUT,MWMO_INPUTAVAILABLE);
    }
};
inline LiveWake& liveWake() {static LiveWake wake; return wake;}
}
