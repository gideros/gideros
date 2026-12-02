#include "gmicrophone.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN 1
#include <Windows.h>
#else
#include <unistd.h>
#endif

#include <stdlib.h>


#if defined(OPENAL_SUBDIR_OPENAL)
#include <OpenAL/al.h>
#include <OpenAL/alc.h>
#elif defined(OPENAL_SUBDIR_AL)
#define AL_ALEXT_PROTOTYPES
#include "AL/alext.h"
#include <AL/al.h>
#include <AL/alc.h>
#else
#include <al.h>
#include <alc.h>
#endif

#ifdef WINSTORE
#undef max
#endif

#include <map>
#ifdef USE_PTHREADS
#include <pthread.h>
#else
#include <thread>
#include <mutex>
#endif
#include <atomic>
#include <math.h>

#ifdef __APPLE__
#include <QApplication>
#include <QPermissions>

static void permissionResult()
{
	
}
#endif

namespace {

static void calculateAmplitudeData(int numChannels, int bitsPerSample, gmicrophone_DataAvailableEvent *event)
{
    int n = event->sampleCount * numChannels;

    if (bitsPerSample == 8)
    {
        const unsigned char *data = (unsigned char*)event->data;

        float sum = 0;
        float peak = 0;

        for (int i = 0; i < n; ++i)
        {
            int d1 = abs((int)data[i] - 128);
            float d2 = d1 / 128.f;
            peak = std::max(peak, d2);
            sum += d2 * d2;
        }

        event->peakAmplitude = peak;
        event->averageAmplitude = (float) sqrt(sum / n);
    }
    else if (bitsPerSample == 16)
    {
        const short *data = (short*)event->data;

        float sum = 0;
        float peak = 0;

        for (int i = 0; i < n; ++i)
        {
            int d1 = abs(data[i]);
            float d2 = d1 / 32768.f;
            peak = std::max(peak, d2);
            sum += d2 * d2;
        }

        event->peakAmplitude = peak;
        event->averageAmplitude = (float) sqrt(sum / n);
    }
}


class GMicrophoneManager
{
public:
    GMicrophoneManager()
    {

    }

    ~GMicrophoneManager()
    {
        while (!microphones_.empty())
            Delete(microphones_.begin()->first);
    }

    void GetDeviceList(std::vector<std::string> &list)
    {
        if (alcIsExtensionPresent(NULL, "ALC_enumeration_EXT") == AL_TRUE)
        {
            char *s = (char *)alcGetString(NULL, ALC_CAPTURE_DEVICE_SPECIFIER);
            if (s) {
                while (*s) {
                    int sl=strlen(s);
                    list.push_back(std::string(s));
                    s+=sl+1;
                }
            }
        }
    }

    g_id Create(const char *deviceName, int numChannels, int sampleRate, int bitsPerSample, gmicrophone_Error *error)
    {
        if (numChannels != 1 && numChannels != 2)
        {
            if (error)
                *error = GMICROPHONE_UNSUPPORTED_FORMAT;
            return 0;
        }

        if (bitsPerSample != 8 && bitsPerSample != 16)
        {
            if (error)
                *error = GMICROPHONE_UNSUPPORTED_FORMAT;
            return 0;
        }

        if (sampleRate < 4000 || sampleRate > 44100)
        {
            if (error)
                *error = GMICROPHONE_UNSUPPORTED_FORMAT;
            return 0;
        }

#ifdef __APPLE__
        // Request permission to access the camera and microphone.
        QMicrophonePermission microphonePermission;
        switch (qApp->checkPermission(microphonePermission))
        {
            case Qt::PermissionStatus::Undetermined:
            {
                qApp->requestPermission(microphonePermission, &permissionResult);
                if (error)
   	                *error = GMICROPHONE_PROMPTING_PERMISSION;
   	            return 0;
            }
            case Qt::PermissionStatus::Denied:
            {
 	           if (error)
 	                *error = GMICROPHONE_CANNOT_OPEN_DEVICE;
 	 		   return 0;
            }
            case Qt::PermissionStatus::Granted:
                break;
        }
 #endif

        ALenum format = 0;
        if (bitsPerSample == 8)
        {
            if (numChannels == 1)
                format = AL_FORMAT_MONO8;
            else if (numChannels == 2)
                format = AL_FORMAT_STEREO8;
        }
        else if (bitsPerSample == 16)
        {
            if (numChannels == 1)
                format = AL_FORMAT_MONO16;
            else if (numChannels == 2)
                format = AL_FORMAT_STEREO16;
        }

        ALCdevice *device=nullptr;
        if (deviceName&&(!strcmp(deviceName,"loopback"))) {
            // nullptr device will mean loopback
        }
        else {
            device = alcCaptureOpenDevice(deviceName, sampleRate, format, sampleRate / 5);
            if (device == NULL)
            {
                if (error)
                    *error = GMICROPHONE_CANNOT_OPEN_DEVICE;
                return 0;
            }
        }

        g_id gid = g_NextId();

        microphones_[gid] = new Microphone(gid, device, numChannels, bitsPerSample, sampleRate);

        if (error)
            *error = GMICROPHONE_NO_ERROR;

        return gid;
    }

    void Delete(g_id microphone)
    {
        std::map<g_id, Microphone*>::iterator iter = microphones_.find(microphone);

        if (iter == microphones_.end())
            return;

        Microphone *microphone2 = iter->second;

        Stop(microphone);
        if (microphone2->device!=nullptr)
            alcCaptureCloseDevice(microphone2->device);

        delete microphone2;

        microphones_.erase(microphone);
    }

    void Start(g_id microphone)
    {
        std::map<g_id, Microphone*>::iterator iter = microphones_.find(microphone);

        if (iter == microphones_.end())
            return;

        Microphone *microphone2 = iter->second;

        if (microphone2->isStarted)
            return;

        microphone2->exit = false;
#ifdef USE_PTHREADS
        pthread_create(&microphone2->thread, NULL, run_s, microphone2);
#else
		microphone2->thread=std::thread(run_s, microphone2);
#endif
        microphone2->isStarted = true;
    }

    void Stop(g_id microphone)
    {
        std::map<g_id, Microphone*>::iterator iter = microphones_.find(microphone);

        if (iter == microphones_.end())
            return;

        Microphone *microphone2 = iter->second;

        if (!microphone2->isStarted)
            return;

        microphone2->exit = true;
#ifdef USE_PTHREADS
        pthread_join(microphone2->thread, NULL);
#else
		microphone2->thread.join();
#endif
        microphone2->isStarted = false;

        gevent_RemoveEventsWithGid(microphone2->gid);
    }

    g_id AddCallback(g_id microphone, gevent_Callback callback, void *udata)
    {
        std::map<g_id, Microphone*>::iterator iter = microphones_.find(microphone);

        if (iter == microphones_.end())
            return 0;

        Microphone *microphone2 = iter->second;

        return microphone2->addCallback(callback, udata);
    }

    void RemoveCallback(g_id microphone, gevent_Callback callback, void *udata)
    {
        std::map<g_id, Microphone*>::iterator iter = microphones_.find(microphone);

        if (iter == microphones_.end())
            return;

        Microphone *microphone2 = iter->second;

        microphone2->removeCallback(callback, udata);
    }

    void RemoveCallbackWithId(g_id microphone, g_id callback)
    {
        std::map<g_id, Microphone*>::iterator iter = microphones_.find(microphone);

        if (iter == microphones_.end())
            return;

        Microphone *microphone2 = iter->second;

        microphone2->removeCallbackWithId(callback);
    }

private:
    static void *run_s(void *arg)
    {
        static_cast<Microphone*>(arg)->run();
        return NULL;
    }

private:
    class Microphone
    {
    public:
        Microphone(g_id gid, ALCdevice *device, int numChannels, int bitsPerSample, int samplerate) :
            gid(gid),
            device(device),
            numChannels(numChannels),
            bitsPerSample(bitsPerSample),
            sampleRate(samplerate),
            isStarted(false)
        {
            bytesPerSample = ((bitsPerSample + 7) / 8) * numChannels;
        }

        void run()
        {
            if (device!=nullptr)
                alcCaptureStart(device);
            else {
#ifdef AL_ALEXT_PROTOTYPES
                outBufferSize=0;
                alHooksTarget=this;
                alSetGlobalOutputHooks(&alHooks);
#endif
            }

            size_t structSize = sizeof(gmicrophone_DataAvailableEvent);

            while (!exit)
            {
                for (int i = 0; i < 10 && !exit; ++i)
                {
#ifdef _WIN32
                    Sleep(10);
#else
                    usleep(10 * 1000);
#endif
                }

                if (exit)
                    break;

                ALint sampleCount;
                if (device!=nullptr)
                    alcGetIntegerv(device, ALC_CAPTURE_SAMPLES, sizeof(sampleCount), &sampleCount);
                else {
#ifdef AL_ALEXT_PROTOTYPES
                    sampleCount=outBufferSize/bytesPerSample;
#endif
                }

                if (sampleCount == 0)
                    continue;

                size_t dataSize = sampleCount * bytesPerSample;

                gmicrophone_DataAvailableEvent *event = (gmicrophone_DataAvailableEvent*)malloc(structSize + dataSize);

                event->microphone = gid;
                event->data = (char*)event + structSize;
                event->sampleCount = sampleCount;

                if (device!=nullptr)
                    alcCaptureSamples(device, event->data, sampleCount);
                else {
#ifdef AL_ALEXT_PROTOTYPES
                    std::lock_guard<std::mutex> lock(outMutex);
                    int sz=sampleCount*bytesPerSample;
                    memcpy(event->data,outBuffer,sz);
                    outBufferSize-=sz;
                    memmove(outBuffer,outBuffer+sz,outBufferSize);
#endif
                }

                calculateAmplitudeData(numChannels, bitsPerSample, event);

                gevent_EnqueueEvent(gid, callback_s, GMICROPHONE_DATA_AVAILABLE_EVENT, event, 1, this);
            }

            if (device!=nullptr)
                alcCaptureStop(device);
            else {
#ifdef AL_ALEXT_PROTOTYPES
                alSetGlobalOutputHooks(nullptr);
#endif
            }
        }

        g_id addCallback(gevent_Callback callback, void *udata)
        {
            return callbackList_.addCallback(callback, udata);
        }

        void removeCallback(gevent_Callback callback, void *udata)
        {
            callbackList_.removeCallback(callback, udata);
        }

        void removeCallbackWithId(g_id callback)
        {
            callbackList_.removeCallbackWithGid(callback);
        }

        g_id gid;
        ALCdevice *device;
        int numChannels;
        int bitsPerSample;
        int bytesPerSample;
        int sampleRate;
        bool isStarted;

#ifdef USE_PTHREADS
        pthread_t thread;
#else
        std::thread thread;
#endif        
        volatile bool exit;

    private:
        static void callback_s(int type, void *event, void *udata)
        {
            static_cast<Microphone*>(udata)->callback(type, event);
        }

        void callback(int type, void *event)
        {
            callbackList_.dispatchEvent(type, event);
        }

#ifdef AL_ALEXT_PROTOTYPES
        std::mutex outMutex;
        std::atomic<size_t> outBufferSize;
        uint8_t outBuffer[16384];
        float outResample[1024*2];
        int resample(const float *inb,int inRate,int inSamples, float *outb, int outRate, bool mix) {
            size_t olen=inSamples*outRate/inRate;
            size_t ilen=inSamples-1;
            float pt=0;
            float ptInc=((float)inRate)/outRate;
            size_t opos=0;
            while (opos<olen) {
                size_t ipos=((size_t)pt);
                float amix=pt-(int)pt;
                float nsmp;
                if (ipos<ilen)
                    nsmp=inb[ipos]*(1-amix)+inb[ipos+1]*amix;
                else
                    nsmp=inb[ipos];
                if (mix)
                    outb[opos++]=(nsmp+outb[opos])/2;
                else
                    outb[opos++]=nsmp;
                pt+=ptInc;
            }
            return opos;
        }
        void output(const float **channels, int nChannels, int nSamples)
        {
            if (nSamples>1024) nSamples=1024;
            if (nChannels>2) nChannels=2;
            if (nChannels<1) return;
            int sSamples=resample(channels[0],48000,nSamples,outResample,sampleRate,false);
            if (nChannels==1)
            {
                if (numChannels==2)
                    memcpy(outResample+1024,outResample,sizeof(float)*sSamples); // 1->2
            }
            else
            {
                if (numChannels==2)
                    resample(channels[1],48000,nSamples,outResample+1024,sampleRate,false);
                else
                    resample(channels[1],48000,nSamples,outResample,sampleRate,true); //2->1
            }

            {
                std::lock_guard<std::mutex> lock(outMutex);
                int rsmp=(sizeof(outBuffer)-outBufferSize)/(bytesPerSample*numChannels);
                if (rsmp>sSamples) rsmp=sSamples;
                if (bytesPerSample==2)
                {
                    signed short *out=(signed short *)(outBuffer+outBufferSize);
                    for (int k=0;k<rsmp;k++) {
                        *(out++)=(signed short)(outResample[k]*32767);
                        if (numChannels==2)
                            *(out++)=(signed short)(outResample[1024+k]*32767);
                    }
                }
                else
                {
                    unsigned char *out=(unsigned char *)(outBuffer+outBufferSize);
                    for (int k=0;k<rsmp;k++) {
                        *(out++)=(unsigned char)(outResample[k]*127+128);
                        if (numChannels==2)
                            *(out++)=(unsigned char)(outResample[1024+k]*127+128);
                    }
                }
                outBufferSize+=rsmp*bytesPerSample*numChannels;
            }
        }

        static void output_s(const float **channels, int nChannel, int nSamples)
        {
            if (alHooksTarget)
                static_cast<Microphone*>(alHooksTarget)->output(channels,nChannel,nSamples);
        }
        static GlobalOutputHooks alHooks;
        static Microphone *alHooksTarget;
#endif

    private:
        gevent_CallbackList callbackList_;
    };

    std::map<g_id, Microphone*> microphones_;
};

GlobalOutputHooks GMicrophoneManager::Microphone::alHooks={
    .output= GMicrophoneManager::Microphone::output_s
};
GMicrophoneManager::Microphone *GMicrophoneManager::Microphone::alHooksTarget=nullptr;


static GMicrophoneManager *s_manager = NULL;

}

extern "C" {

void gmicrophone_Init()
{
    s_manager = new GMicrophoneManager;
}

void gmicrophone_Cleanup()
{
    delete s_manager;
    s_manager = NULL;
}

g_id gmicrophone_Create(const char *deviceName, int numChannels, int sampleRate, int bitsPerSample, gmicrophone_Error *error)
{
    return s_manager->Create(deviceName, numChannels, sampleRate, bitsPerSample, error);
}

void gmicrophone_Delete(g_id microphone)
{
    s_manager->Delete(microphone);
}

void gmicrophone_Start(g_id microphone)
{
    s_manager->Start(microphone);
}

void gmicrophone_Stop(g_id microphone)
{
    s_manager->Stop(microphone);
}

g_id gmicrophone_AddCallback(g_id microphone, gevent_Callback callback, void *udata)
{
    return s_manager->AddCallback(microphone, callback, udata);
}

void gmicrophone_RemoveCallback(g_id microphone, gevent_Callback callback, void *udata)
{
    s_manager->RemoveCallback(microphone, callback, udata);
}

void gmicrophone_RemoveCallbackWithId(g_id microphone, g_id callback)
{
    s_manager->RemoveCallbackWithId(microphone, callback);
}

}

void gmicrophone_GetDeviceList(std::vector<std::string> &list)
{
    s_manager->GetDeviceList(list);
}
