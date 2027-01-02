/**
 * Furnace Tracker - multi-system chiptune tracker
 * Copyright (C) 2021-2027 tildearrow and contributors
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program; if not, write to the Free Software Foundation, Inc.,
 * 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
 */

#include "sample.h"
#include "../ta-log.h"
#include <stdio.h>
#include "../fileutils.h"
#include <math.h>
#include <string.h>
#include <stdlib.h>
#ifdef HAVE_SNDFILE
#include "sfWrapper.h"
#endif
#include "filter.h"
#include "bsr.h"

extern "C" {
#include "../../extern/adpcm/bs_codec.h"
#include "../../extern/adpcm/oki_codec.h"
#include "../../extern/adpcm/yma_codec.h"
#include "../../extern/adpcm/ymb_codec.h"
#include "../../extern/adpcm/ymz_codec.h"
}
#include "../../extern/adpcm-xq-s/adpcm-lib.h"
#include "brrUtils.h"

DivSampleHistory::~DivSampleHistory() {
  if (data!=NULL) delete[] data;
}

void DivSample::putSampleData(SafeWriter* w) {
  size_t blockStartSeek, blockEndSeek;

  w->write("SMP2",4);
  blockStartSeek=w->tell();
  w->writeI(0);

  w->writeString(name,false);
  w->writeI(samples);
  w->writeI(centerRate);
  w->writeI(centerRate);
  w->writeC(depth);
  w->writeC(loopMode);
  w->writeC(brrEmphasis);
  w->writeC((dither?1:0)|(brrNoFilter?2:0));
  w->writeI(loop?loopStart:-1);
  w->writeI(loop?loopEnd:-1);

  for (int i=0; i<DIV_MAX_SAMPLE_TYPE; i++) {
    unsigned int out=0;
    for (int j=0; j<DIV_MAX_CHIPS; j++) {
      if (renderOn[i][j]) out|=1<<j;
    }
    w->writeI(out);
  }

#ifdef TA_BIG_ENDIAN
  // store 16-bit samples as little-endian
  if (depth==DIV_SAMPLE_DEPTH_16BIT) {
    unsigned char* sampleBuf=(unsigned char*)getCurBuf();
    size_t bufLen=getCurBufLen();
    for (size_t i=0; i<bufLen; i+=2) {
      w->writeC(sampleBuf[i+1]);
      w->writeC(sampleBuf[i]);
    }
  } else {
    w->write(getCurBuf(),getCurBufLen());
  }
#else
  w->write(getCurBuf(),getCurBufLen());
#endif

  blockEndSeek=w->tell();
  w->seek(blockStartSeek,SEEK_SET);
  w->writeI(blockEndSeek-blockStartSeek-4);
  w->seek(0,SEEK_END);
}

// Delek why
static double samplePitchesSD[11]={
  0.1666666666, 0.2, 0.25, 0.333333333, 0.5,
  1,
  2, 3, 4, 5, 6
};

DivDataErrors DivSample::readSampleData(SafeReader& reader, short version) {
  int vol=0;
  int pitch=0;
  char magic[4];

  reader.read(magic,4);
  if (memcmp(magic,"SMPL",4)!=0 && memcmp(magic,"SMP2",4)!=0) {
    logV("header is invalid: %c%c%c%c",magic[0],magic[1],magic[2],magic[3]);
    return DIV_DATA_INVALID_HEADER;
  }
  bool isNewSample=(memcmp(magic,"SMP2",4)==0);
  reader.readI();
  if (!isNewSample) logV("(old sample)");

  name=reader.readString();
  samples=reader.readI();
  if (!isNewSample) {
    loopEnd=samples;
  }
  // just in case it's not new sample, it's a very old version and we gotta read a rate.
  centerRate=reader.readI();
  legacyRate=centerRate;

  if (isNewSample) {
    centerRate=reader.readI();
    depth=(DivSampleDepth)reader.readC();
    if (version>=123) {
      loopMode=(DivSampleLoopMode)reader.readC();
    } else {
      loopMode=DIV_SAMPLE_LOOP_FORWARD;
      reader.readC();
    }

    if (version>=129) {
      brrEmphasis=reader.readC();
    } else {
      reader.readC();
    }
    if (version>=159) {
      signed char c=reader.readC();
      dither=c&1;
      if (version>=213) brrNoFilter=c&2;
    } else {
      reader.readC();
    }

    loopStart=reader.readI();
    loopEnd=reader.readI();
    loop=(loopStart>=0)&&(loopEnd>=0);

    for (int i=0; i<DIV_MAX_SAMPLE_TYPE; i++) {
      unsigned int outMask=(unsigned int)reader.readI();
      for (int j=0; j<DIV_MAX_CHIPS; j++) {
        renderOn[i][j]=outMask&(1<<j);
      }
    }
  } else {
    if (version<58) {
      vol=reader.readS();
      pitch=reader.readS();
    } else {
      reader.readI();
    }
    depth=(DivSampleDepth)reader.readC();

    // reserved
    reader.readC();

    // while version 32 stored this value, it was unused.
    if (version>=38) {
      centerRate=(unsigned short)reader.readS();
    } else {
      reader.readS();
    }

    if (version>=19) {
      loopStart=reader.readI();
      loop=(loopStart>=0)&&(loopEnd>=0);
    } else {
      reader.readI();
    }
  }

  if (version>=58) { // modern sample
    if (init(samples)) {
      reader.read(getCurBuf(),getCurBufLen());
    }
#ifdef TA_BIG_ENDIAN
    // convert 16-bit samples to big-endian
    if (depth==DIV_SAMPLE_DEPTH_16BIT) {
      unsigned char* sampleBuf=(unsigned char*)getCurBuf();
      size_t sampleBufLen=getCurBufLen();
      for (size_t pos=0; pos<sampleBufLen; pos+=2) {
        sampleBuf[pos]^=sampleBuf[pos+1];
        sampleBuf[pos+1]^=sampleBuf[pos];
        sampleBuf[pos]^=sampleBuf[pos+1];
      }
    }
#endif
  } else { // legacy sample
    unsigned int length=samples;
    if (length>16777215) {
      // yeah I know this is a terrible idea...
      length=16777215;
    }
    short* data=new short[length];
    reader.read(data,2*length);

#ifdef TA_BIG_ENDIAN
    // convert 16-bit samples to big-endian
    for (int pos=0; pos<length; pos++) {
      data[pos]=((unsigned short)data[pos]>>8)|((unsigned short)data[pos]<<8);
    }
#endif

    if (pitch!=5) {
      logD("scaling from %d...",pitch);
    }

    // render data
    if (depth!=DIV_SAMPLE_DEPTH_8BIT && depth!=DIV_SAMPLE_DEPTH_16BIT) {
      logW("sample depth is wrong! (%d)",(int)depth);
      depth=DIV_SAMPLE_DEPTH_16BIT;
    }
    samples=(double)samples/samplePitchesSD[pitch];
    if (init(samples)) {
      unsigned int k=0;
      float mult=(float)(vol)/50.0f;
      for (double j=0; j<length; j+=samplePitchesSD[pitch]) {
        if (k>=samples) {
          break;
        }
        if (depth==DIV_SAMPLE_DEPTH_8BIT) {
          float next=(float)(data[(unsigned int)j]-0x80)*mult;
          data8[k++]=fmin(fmax(next,-128),127);
        } else {
          float next=(float)data[(unsigned int)j]*mult;
          data16[k++]=fmin(fmax(next,-32768),32767);
        }
      }
    }

    delete[] data;
  }

  return DIV_DATA_SUCCESS;
}

bool DivSample::isLoopable() {
  return loop && ((loopStart>=0 && loopStart<loopEnd) && (loopEnd>loopStart && loopEnd<=(int)samples));
}

int DivSample::getSampleOffset(int offset, int length, DivSampleDepth depth) {
  if ((length==0) || (offset==length)) {
    int off=offset;
    switch (depth) {
      case DIV_SAMPLE_DEPTH_1BIT:
        off=(offset+7)/8;
        break;
      case DIV_SAMPLE_DEPTH_1BIT_DPCM:
        off=(offset+7)/8;
        break;
      case DIV_SAMPLE_DEPTH_YMZ_ADPCM:
        off=(offset+1)/2;
        break;
      case DIV_SAMPLE_DEPTH_QSOUND_ADPCM:
        off=(offset+1)/2;
        break;
      case DIV_SAMPLE_DEPTH_ADPCM_A:
        off=(offset+1)/2;
        break;
      case DIV_SAMPLE_DEPTH_ADPCM_B:
        off=(offset+1)/2;
        break;
      case DIV_SAMPLE_DEPTH_ADPCM_K:
        off=(offset+1)/2;
        break;
      case DIV_SAMPLE_DEPTH_8BIT:
        off=offset;
        break;
      case DIV_SAMPLE_DEPTH_BRR:
        off=9*((offset+15)/16);
        break;
      case DIV_SAMPLE_DEPTH_VOX:
        off=(offset+1)/2;
        break;
      case DIV_SAMPLE_DEPTH_MULAW:
        off=offset;
        break;
      case DIV_SAMPLE_DEPTH_C219:
        off=offset;
        break;
      case DIV_SAMPLE_DEPTH_IMA_ADPCM:
        off=(offset+1)/2;
        break;
      case DIV_SAMPLE_DEPTH_12BIT:
        off=((offset*3)+1)/2;
        break;
      case DIV_SAMPLE_DEPTH_16BIT:
        off=offset*2;
        break;
      case DIV_SAMPLE_DEPTH_4BIT:
        off=(offset+1)/2;
        break;
      case DIV_SAMPLE_DEPTH_FCE_DPCM:
        off=4+offset;
        break;
      case DIV_SAMPLE_DEPTH_LA32:
        off=offset*2;
        break;
      case DIV_SAMPLE_DEPTH_LDPCM:
        off=offset;
        break;
      default:
        break;
    }
    return off;
  } else {
    int off=offset;
    int len=length;
    switch (depth) {
      case DIV_SAMPLE_DEPTH_1BIT:
        off=(offset+7)/8;
        len=(length+7)/8;
        break;
      case DIV_SAMPLE_DEPTH_1BIT_DPCM:
        off=(offset+7)/8;
        len=(length+7)/8;
        break;
      case DIV_SAMPLE_DEPTH_YMZ_ADPCM:
        off=(offset+1)/2;
        len=(length+1)/2;
        break;
      case DIV_SAMPLE_DEPTH_QSOUND_ADPCM:
        off=(offset+1)/2;
        len=(length+1)/2;
        break;
      case DIV_SAMPLE_DEPTH_ADPCM_A:
        off=(offset+1)/2;
        len=(length+1)/2;
        break;
      case DIV_SAMPLE_DEPTH_ADPCM_B:
        off=(offset+1)/2;
        len=(length+1)/2;
        break;
      case DIV_SAMPLE_DEPTH_ADPCM_K:
        off=(offset+1)/2;
        len=(length+1)/2;
        break;
      case DIV_SAMPLE_DEPTH_8BIT:
        off=offset;
        len=length;
        break;
      case DIV_SAMPLE_DEPTH_BRR:
        off=9*((offset+15)/16);
        len=9*((length+15)/16);
        break;
      case DIV_SAMPLE_DEPTH_VOX:
        off=(offset+1)/2;
        len=(length+1)/2;
        break;
      case DIV_SAMPLE_DEPTH_MULAW:
        off=offset;
        len=length;
        break;
      case DIV_SAMPLE_DEPTH_C219:
        off=offset;
        len=length;
        break;
      case DIV_SAMPLE_DEPTH_IMA_ADPCM:
        off=(offset+1)/2;
        len=(length+1)/2;
        break;
      case DIV_SAMPLE_DEPTH_12BIT:
        off=((offset*3)+1)/2;
        len=((length*3)+1)/2;
        break;
      case DIV_SAMPLE_DEPTH_4BIT:
        off=(offset+1)/2;
        len=(length+1)/2;
        break;
      case DIV_SAMPLE_DEPTH_16BIT:
        off=offset*2;
        len=length*2;
        break;
      case DIV_SAMPLE_DEPTH_FCE_DPCM:
        off=4+offset;
        len=4+length;
        break;
      case DIV_SAMPLE_DEPTH_LA32:
        off=offset*2;
        len=length*2;
        break;
      case DIV_SAMPLE_DEPTH_LDPCM:
        off=offset;
        len=length;
        break;
      default:
        break;
    }
    return isLoopable()?off:len;
  }
}

int DivSample::getLoopStartPosition(DivSampleDepth depth) {
  return getSampleOffset(loopStart,0,depth);
}

int DivSample::getLoopEndPosition(DivSampleDepth depth) {
  return getSampleOffset(loopEnd,samples,depth);
}

int DivSample::getEndPosition(DivSampleDepth depth) {
  int off=samples;
  switch (depth) {
    case DIV_SAMPLE_DEPTH_1BIT:
      off=length1;
      break;
    case DIV_SAMPLE_DEPTH_1BIT_DPCM:
      off=lengthDPCM;
      break;
    case DIV_SAMPLE_DEPTH_YMZ_ADPCM:
      off=lengthZ;
      break;
    case DIV_SAMPLE_DEPTH_QSOUND_ADPCM:
      off=lengthQSoundA;
      break;
    case DIV_SAMPLE_DEPTH_ADPCM_A:
      off=lengthA;
      break;
    case DIV_SAMPLE_DEPTH_ADPCM_B:
      off=lengthB;
      break;
    case DIV_SAMPLE_DEPTH_ADPCM_K:
      off=lengthK;
      break;
    case DIV_SAMPLE_DEPTH_8BIT:
      off=length8;
      break;
    case DIV_SAMPLE_DEPTH_BRR:
      off=lengthBRR;
      break;
    case DIV_SAMPLE_DEPTH_VOX:
      off=lengthVOX;
      break;
    case DIV_SAMPLE_DEPTH_MULAW:
      off=lengthMuLaw;
      break;
    case DIV_SAMPLE_DEPTH_C219:
      off=lengthC219;
      break;
    case DIV_SAMPLE_DEPTH_IMA_ADPCM:
      off=lengthIMA;
      break;
    case DIV_SAMPLE_DEPTH_12BIT:
      off=length12;
      break;
    case DIV_SAMPLE_DEPTH_4BIT:
      off=length4;
      break;
    case DIV_SAMPLE_DEPTH_16BIT:
      off=length16;
      break;
    case DIV_SAMPLE_DEPTH_FCE_DPCM:
      off=lengthFCE;
      break;
    case DIV_SAMPLE_DEPTH_LA32:
      off=lengthLA32;
      break;
    case DIV_SAMPLE_DEPTH_LDPCM:
      off=lengthLDPCM;
      break;
    default:
      break;
  }
  return off;
}

void DivSample::setSampleCount(unsigned int count) {
  samples=count;
  if ((!isLoopable()) || loopEnd<0 || loopEnd>(int)samples) loopEnd=samples;
}

bool DivSample::save(const char* path) {
#ifndef HAVE_SNDFILE
  logE("Furnace was not compiled with libsndfile!");
  return false;
#else
  SNDFILE* f;
  SF_INFO si;
  SFWrapper sfWrap;
  memset(&si,0,sizeof(SF_INFO));

  if (length16<1) return false;

  si.channels=1;
  si.samplerate=centerRate;
  switch (depth) {
    case DIV_SAMPLE_DEPTH_8BIT: // 8-bit
      si.format=SF_FORMAT_PCM_U8|SF_FORMAT_WAV;
      break;
    default: // 16-bit
      si.format=SF_FORMAT_PCM_16|SF_FORMAT_WAV;
      break;
  }

  f=sfWrap.doOpen(path,SFM_WRITE,&si);

  if (f==NULL) {
    logE("could not open wave file for saving! %s",sf_error_number(sf_error(f)));
    return false;
  }

  SF_INSTRUMENT inst;
  memset(&inst, 0, sizeof(inst));
  inst.gain = 1;
  // TODO: fix
  short pitch = (0x3c * 100) + 50 - (log2((double)centerRate/8372.0) * 12.0 * 100.0);
  inst.basenote = pitch / 100;
  inst.detune = 50 - (pitch % 100);
  inst.velocity_hi = 0x7f;
  inst.key_hi = 0x7f;
  if(isLoopable())
  {
    inst.loop_count = 1;
    inst.loops[0].mode = (int)loopMode+SF_LOOP_FORWARD;
    inst.loops[0].start = loopStart;
    inst.loops[0].end = loopEnd;
  }
  sf_command(f, SFC_SET_INSTRUMENT, &inst, sizeof(inst));

  switch (depth) {
    case DIV_SAMPLE_DEPTH_8BIT: {
      // convert from signed to unsigned
      unsigned char* buf=new unsigned char[length8];
      for (size_t i=0; i<length8; i++) {
        buf[i]=data8[i]^0x80;
      }
      sf_write_raw(f,buf,length8);
      delete[] buf;
      break;
    }
    default:
      sf_writef_short(f,data16,samples);
      break;
  }

  sfWrap.doClose();

  return true;
#endif
}

bool DivSample::saveRaw(const char* path) {
  if (samples<1) {
    logE("sample is empty though!");
    return false;
  }

  FILE* f=ps_fopen(path,"wb");
  if (f==NULL) {
    logE("could not save sample: %s!",strerror(errno));
    return false;
  }
  if (depth==DIV_SAMPLE_DEPTH_BRR) {
    if (isLoopable()) {
      unsigned short loopPos=getLoopStartPosition(DIV_SAMPLE_DEPTH_BRR);
      fputc(loopPos&0xff,f);
      fputc(loopPos>>8,f);
    } else {
      fputc(0,f);
      fputc(0,f);
    }
  }

  if (fwrite(getCurBuf(),1,getCurBufLen(),f)!=getCurBufLen()) {
    logW("did not write entire instrument!");
  }
  fclose(f);
  return true;
}

// 16-bit memory is padded to 512, to make things easier for ADPCM-A/B.
bool DivSample::initInternal(DivSampleDepth d, int count) {
  if (count<0) {
    logE("initInternal(%d,%d) - NEGATIVE!",(int)d,count);
    return false;
  }
  logV("initInternal(%d,%d)",(int)d,count);
  switch (d) {
    case DIV_SAMPLE_DEPTH_1BIT: // 1-bit
      if (data1!=NULL) delete[] data1;
      length1=(count+7)/8;
      data1=new unsigned char[length1];
      memset(data1,0,length1);
      break;
    case DIV_SAMPLE_DEPTH_1BIT_DPCM: // DPCM
      if (dataDPCM!=NULL) delete[] dataDPCM;
      lengthDPCM=1+((((count-1)/8)+15)&(~15));
      dataDPCM=new unsigned char[lengthDPCM];
      memset(dataDPCM,0xaa,lengthDPCM);
      break;
    case DIV_SAMPLE_DEPTH_YMZ_ADPCM: // YMZ ADPCM
      if (dataZ!=NULL) delete[] dataZ;
      lengthZ=(count+1)/2;
      // for padding AICA sample
      dataZ=new unsigned char[(lengthZ+3)&(~0x03)];
      memset(dataZ,0,(lengthZ+3)&(~0x03));
      break;
    case DIV_SAMPLE_DEPTH_QSOUND_ADPCM: // QSound ADPCM
      if (dataQSoundA!=NULL) delete[] dataQSoundA;
      lengthQSoundA=(count+1)/2;
      dataQSoundA=new unsigned char[lengthQSoundA];
      memset(dataQSoundA,0,lengthQSoundA);
      break;
    case DIV_SAMPLE_DEPTH_ADPCM_A: // ADPCM-A
      if (dataA!=NULL) delete[] dataA;
      lengthA=(((count+1)/2)+255)&(~0xff);
      dataA=new unsigned char[(lengthA+255)&(~0xff)];
      memset(dataA,0x80,(lengthA+255)&(~0xff));
      break;
    case DIV_SAMPLE_DEPTH_ADPCM_B: // ADPCM-B
      if (dataB!=NULL) delete[] dataB;
      lengthB=(((count+1)/2)+255)&(~0xff);
      dataB=new unsigned char[(lengthB+255)&(~0xff)];
      memset(dataB,0x80,(lengthB+255)&(~0xff));
      break;
    case DIV_SAMPLE_DEPTH_ADPCM_K: // K05 ADPCM
      if (dataK!=NULL) delete[] dataK;
      lengthK=(count+1)/2;
      dataK=new unsigned char[(lengthK+255)&(~0xff)];
      memset(dataK,0,(lengthK+255)&(~0xff));
      break;
    case DIV_SAMPLE_DEPTH_8BIT: // 8-bit
      if (data8!=NULL) delete[] data8;
      length8=count;
      // for padding X1-010 sample
      data8=new signed char[(count+4095)&(~0xfff)];
      memset(data8,0,(count+4095)&(~0xfff));
      break;
    case DIV_SAMPLE_DEPTH_BRR: // BRR
      if (dataBRR!=NULL) delete[] dataBRR;
      lengthBRR=9*((count+15)/16);
      dataBRR=new unsigned char[lengthBRR+9];
      memset(dataBRR,0,lengthBRR+9);
      break;
    case DIV_SAMPLE_DEPTH_FCE_DPCM: { // FCE-DPCM (Roland GP)
      if (dataFCE!=NULL) delete[] dataFCE;
      unsigned int blocks=(count+15)/16;
      lengthFCE=4+count+blocks;
      dataFCE=new unsigned char[lengthFCE+32];
      memset(dataFCE,0,lengthFCE+32);
      dataFCE[0]=count&0xff;
      dataFCE[1]=(count>>8)&0xff;
      dataFCE[2]=(count>>16)&0xff;
      dataFCE[3]=(count>>24)&0xff;
      break;
    }
    case DIV_SAMPLE_DEPTH_LA32: // LA32 wave ROM pairs (2 bytes per sample)
      if (dataLA32!=NULL) delete[] dataLA32;
      lengthLA32=count*2;
      dataLA32=new unsigned char[lengthLA32+32];
      memset(dataLA32,0,lengthLA32+32);
      break;
    case DIV_SAMPLE_DEPTH_LDPCM: // LDPCM deltas (1 byte per sample)
      if (dataLDPCM!=NULL) delete[] dataLDPCM;
      lengthLDPCM=count;
      dataLDPCM=new unsigned char[lengthLDPCM+32];
      memset(dataLDPCM,0,lengthLDPCM+32);
      break;
    case DIV_SAMPLE_DEPTH_VOX: // VOX
      if (dataVOX!=NULL) delete[] dataVOX;
      lengthVOX=(count+1)/2;
      dataVOX=new unsigned char[lengthVOX];
      memset(dataVOX,0,lengthVOX);
      break;
    case DIV_SAMPLE_DEPTH_MULAW: // 8-bit µ-law
      if (dataMuLaw!=NULL) delete[] dataMuLaw;
      lengthMuLaw=count;
      dataMuLaw=new unsigned char[(count+4095)&(~0xfff)];
      memset(dataMuLaw,0,(count+4095)&(~0xfff));
      break;
    case DIV_SAMPLE_DEPTH_C219: // 8-bit C219 "μ-law"
      if (dataC219!=NULL) delete[] dataC219;
      lengthC219=count;
      dataC219=new unsigned char[(count+4095)&(~0xfff)];
      memset(dataC219,0,(count+4095)&(~0xfff));
      break;
    case DIV_SAMPLE_DEPTH_IMA_ADPCM: // IMA ADPCM
      if (dataIMA!=NULL) delete[] dataIMA;
      lengthIMA=4+((count+1)/2);
      dataIMA=new unsigned char[lengthIMA];
      memset(dataIMA,0,lengthIMA);
      break;
    case DIV_SAMPLE_DEPTH_12BIT: // 12-bit PCM (MultiPCM)
      if (data12!=NULL) delete[] data12;
      length12=((count*3)+1)/2;
      data12=new unsigned char[length12+8];
      memset(data12,0,length12+8);
      break;
    case DIV_SAMPLE_DEPTH_4BIT:
      if (data4!=NULL) delete[] data4;
      length4=(count+1)/2;
      data4=new unsigned char[length4];
      memset(data4,0,length4);
      break;
    case DIV_SAMPLE_DEPTH_16BIT: // 16-bit
      if (data16!=NULL) delete[] data16;
      length16=count*2;
      data16=new short[(count+511)&(~0x1ff)];
      memset(data16,0,((count+511)&(~0x1ff))*sizeof(short));
      break;
    default:
      return false;
  }
  return true;
}

bool DivSample::init(int count) {
  if (count<0 || count>16777215) {
    logE("tried to init sample with length %d!",count);
    return false;
  }
  if (!initInternal(depth,count)) return false;
  setSampleCount(count);
  return true;
}

bool DivSample::resize(unsigned int count) {
  if (depth==DIV_SAMPLE_DEPTH_8BIT) {
    if (data8!=NULL) {
      signed char* oldData8=data8;
      data8=NULL;
      initInternal(DIV_SAMPLE_DEPTH_8BIT,count);
      memcpy(data8,oldData8,MIN(count,samples));
      delete[] oldData8;
    } else {
      initInternal(DIV_SAMPLE_DEPTH_8BIT,count);
    }
    setSampleCount(count);
    return true;
  } else if (depth==DIV_SAMPLE_DEPTH_16BIT) {
    if (data16!=NULL) {
      short* oldData16=data16;
      data16=NULL;
      initInternal(DIV_SAMPLE_DEPTH_16BIT,count);
      memcpy(data16,oldData16,sizeof(short)*MIN(count,samples));
      delete[] oldData16;
    } else {
      initInternal(DIV_SAMPLE_DEPTH_16BIT,count);
    }
    setSampleCount(count);
    return true;
  }
  return false;
}

bool DivSample::strip(unsigned int begin, unsigned int end) {
  if (begin>samples) begin=samples;
  if (end>samples) end=samples;
  int count=samples-(end-begin);
  if (count<=0) {
    loopStart=-1;
    loopEnd=-1;
    loop=false;
    return resize(0);
  }
  if (loopStart>(int)begin && loopEnd<(int)end) {
    loopStart=-1;
    loopEnd=-1;
    loop=false;
  } else {
    if (loopStart<(int)end && loopStart>(int)begin) {
      loopStart=end;
    }
    if (loopStart>(int)begin && loopEnd>(int)begin) {
      loopStart-=end-begin;
      loopEnd-=end-begin;
      if (loopEnd<0) loopEnd=0;
      if (loopStart<0) loopStart=0;
    } else if (loopEnd>(int)begin) {
      loopEnd=begin;
    }
  }
  if (loopStart>loopEnd) {
    loopStart=-1;
    loopEnd=-1;
    loop=false;
  }
  if (depth==DIV_SAMPLE_DEPTH_8BIT) {
    if (data8!=NULL) {
      signed char* oldData8=data8;
      data8=NULL;
      initInternal(DIV_SAMPLE_DEPTH_8BIT,count);
      if (begin>0) {
        memcpy(data8,oldData8,begin);
      }
      if (samples-end>0) {
        memcpy(data8+begin,oldData8+end,samples-end);
      }
      delete[] oldData8;
    } else {
      // do nothing
      return true;
    }
    setSampleCount(count);
    return true;
  } else if (depth==DIV_SAMPLE_DEPTH_16BIT) {
    if (data16!=NULL) {
      short* oldData16=data16;
      data16=NULL;
      initInternal(DIV_SAMPLE_DEPTH_16BIT,count);
      if (begin>0) {
        memcpy(data16,oldData16,sizeof(short)*begin);
      }
      if (samples-end>0) {
        memcpy(&(data16[begin]),&(oldData16[end]),sizeof(short)*(samples-end));
      }
      delete[] oldData16;
    } else {
      // do nothing
      return true;
    }
    setSampleCount(count);
    return true;
  }
  return false;
}

bool DivSample::trim(unsigned int begin, unsigned int end) {
  int count=end-begin;
  if (count==0) return true;
  if (begin==0 && end==samples) return true;
  if (((int)begin<loopStart && (int)end<loopStart) || ((int)begin>loopEnd && (int)end>loopEnd)) {
    loopStart=-1;
    loopEnd=-1;
    loop=false;
  } else {
    loopStart-=begin;
    loopEnd-=begin;
    if (loopStart<0) loopStart=0;
    if (loopEnd>count) loopEnd=count;
  }
  if (depth==DIV_SAMPLE_DEPTH_8BIT) {
    if (data8!=NULL) {
      signed char* oldData8=data8;
      data8=NULL;
      initInternal(DIV_SAMPLE_DEPTH_8BIT,count);
      memcpy(data8,oldData8+begin,count);
      delete[] oldData8;
    } else {
      // do nothing
      return true;
    }
    setSampleCount(count);
    return true;
  } else if (depth==DIV_SAMPLE_DEPTH_16BIT) {
    if (data16!=NULL) {
      short* oldData16=data16;
      data16=NULL;
      initInternal(DIV_SAMPLE_DEPTH_16BIT,count);
      memcpy(data16,&(oldData16[begin]),sizeof(short)*count);
      delete[] oldData16;
    } else {
      // do nothing
      return true;
    }
    setSampleCount(count);
    return true;
  }
  return false;
}

bool DivSample::insert(unsigned int pos, unsigned int length) {
  unsigned int count=samples+length;
  if (pos>samples) pos=samples;

  if (depth==DIV_SAMPLE_DEPTH_8BIT) {
    if (data8!=NULL) {
      signed char* oldData8=data8;
      data8=NULL;
      initInternal(DIV_SAMPLE_DEPTH_8BIT,count);
      if (pos>0) {
        memcpy(data8,oldData8,pos);
      }
      if (count-pos-length>0) {
        memcpy(data8+pos+length,oldData8+pos,count-pos-length);
      }
      delete[] oldData8;
    } else {
      initInternal(DIV_SAMPLE_DEPTH_8BIT,count);
    }
    setSampleCount(count);
    return true;
  } else if (depth==DIV_SAMPLE_DEPTH_16BIT) {
    if (data16!=NULL) {
      short* oldData16=data16;
      data16=NULL;
      initInternal(DIV_SAMPLE_DEPTH_16BIT,count);
      if (pos>0) {
        memcpy(data16,oldData16,sizeof(short)*pos);
      }
      if (count-pos-length>0) {
        memcpy(&(data16[pos+length]),&(oldData16[pos]),sizeof(short)*(count-pos-length));
      }
      delete[] oldData16;
    } else {
      initInternal(DIV_SAMPLE_DEPTH_16BIT,count);
    }
    setSampleCount(count);
    return true;
  }
  return false;
}

void DivSample::convert(DivSampleDepth newDepth, unsigned int formatMask) {
  render(formatMask|(1U<<newDepth));
  depth=newDepth;
  switch (depth) {
    case DIV_SAMPLE_DEPTH_1BIT:
      setSampleCount((samples+7)&(~7));
      break;
    case DIV_SAMPLE_DEPTH_1BIT_DPCM:
      if (samples) {
        setSampleCount((1+((((samples-1)/8)+15)&(~15)))<<3);
      } else {
        setSampleCount(8);
      }
      break;
    case DIV_SAMPLE_DEPTH_YMZ_ADPCM:
      setSampleCount(((lengthZ+3)&(~0x03))*2);
      break;
    case DIV_SAMPLE_DEPTH_QSOUND_ADPCM: // QSound ADPCM
      setSampleCount((samples+1)&(~1));
      break;
    case DIV_SAMPLE_DEPTH_ADPCM_A: // ADPCM-A
      setSampleCount((samples+511)&(~511));
      break;
    case DIV_SAMPLE_DEPTH_ADPCM_B: // ADPCM-B
      setSampleCount((samples+511)&(~511));
      break;
    case DIV_SAMPLE_DEPTH_ADPCM_K: // K05 ADPCM
      setSampleCount((samples+1)&(~1));
      break;
    case DIV_SAMPLE_DEPTH_BRR: // BRR
      setSampleCount(16*(lengthBRR/9));
      break;
    case DIV_SAMPLE_DEPTH_FCE_DPCM: // FCE-DPCM
      // the FCE stream holds one delta per sample, so there is nothing to round
      // or truncate: the sample keeps the length the user gave it (this used to
      // set the sample count from the delta count, which added one sample at
      // the loop start, cut the sample down to loopEnd when the loop ended
      // early, and padded one-shots up to a multiple of 16).
      break;
    case DIV_SAMPLE_DEPTH_LA32: // LA32: one stored pair per sample, nothing to round
      break;
    case DIV_SAMPLE_DEPTH_LDPCM: // LDPCM: one stored byte per sample, nothing to round
      break;
    case DIV_SAMPLE_DEPTH_VOX: // VOX
      setSampleCount((samples+1)&(~1));
      break;
    case DIV_SAMPLE_DEPTH_4BIT:
      setSampleCount((samples+1)&(~1));
      break;
    default:
      break;
  }
  render(formatMask|(1U<<newDepth));
}

#define RESAMPLE_BEGIN \
  if (samples<1) return true; \
  int finalCount=(double)samples*(tRate/sRate); \
  signed char* oldData8=data8; \
  short* oldData16=data16; \
  if (depth==DIV_SAMPLE_DEPTH_16BIT) { \
    if (data16!=NULL) { \
      data16=NULL; \
      initInternal(DIV_SAMPLE_DEPTH_16BIT,finalCount); \
    } \
  } else if (depth==DIV_SAMPLE_DEPTH_8BIT) {  \
    if (data8!=NULL) { \
      data8=NULL; \
      initInternal(DIV_SAMPLE_DEPTH_8BIT,finalCount); \
    } \
  } else { \
    return false; \
  }

#define RESAMPLE_END \
  if (loopStart>=0) loopStart=(double)loopStart*(tRate/sRate); \
  if (loopEnd>=0) loopEnd=(double)loopEnd*(tRate/sRate); \
  centerRate=(int)((double)centerRate*(tRate/sRate)); \
  samples=finalCount; \
  if (depth==DIV_SAMPLE_DEPTH_16BIT) { \
    delete[] oldData16; \
  } else if (depth==DIV_SAMPLE_DEPTH_8BIT) { \
    delete[] oldData8; \
  }

bool DivSample::resampleNone(double sRate, double tRate) {
  RESAMPLE_BEGIN;

  if (depth==DIV_SAMPLE_DEPTH_16BIT) {
    for (int i=0; i<finalCount; i++) {
      unsigned int pos=(unsigned int)((double)i*(sRate/tRate));
      if (pos>=samples) {
        data16[i]=0;
      } else {
        data16[i]=oldData16[pos];
      }
    }
  } else if (depth==DIV_SAMPLE_DEPTH_8BIT) {
    for (int i=0; i<finalCount; i++) {
      unsigned int pos=(unsigned int)((double)i*(sRate/tRate));
      if (pos>=samples) {
        data8[i]=0;
      } else {
        data8[i]=oldData8[pos];
      }
    }
  }

  RESAMPLE_END;
  return true;
}

bool DivSample::resampleLinear(double sRate, double tRate) {
  RESAMPLE_BEGIN;

  double posFrac=0;
  unsigned int posInt=0;
  double factor=sRate/tRate;

  if (depth==DIV_SAMPLE_DEPTH_16BIT) {
    for (int i=0; i<finalCount; i++) {
      short s1=(posInt>=samples)?0:oldData16[posInt];
      short s2=(posInt+1>=samples)?((loopStart>=0 && loopStart<(int)samples)?oldData16[loopStart]:0):oldData16[posInt+1];

      data16[i]=s1+(float)(s2-s1)*posFrac;

      posFrac+=factor;
      while (posFrac>=1.0) {
        posFrac-=1.0;
        posInt++;
      }
    }
  } else if (depth==DIV_SAMPLE_DEPTH_8BIT) {
    for (int i=0; i<finalCount; i++) {
      short s1=(posInt>=samples)?0:oldData8[posInt];
      short s2=(posInt+1>=samples)?((loopStart>=0 && loopStart<(int)samples)?oldData8[loopStart]:0):oldData8[posInt+1];

      data8[i]=s1+(float)(s2-s1)*posFrac;

      posFrac+=factor;
      while (posFrac>=1.0) {
        posFrac-=1.0;
        posInt++;
      }
    }
  }

  RESAMPLE_END;
  return true;
}

bool DivSample::resampleCubic(double sRate, double tRate) {
  RESAMPLE_BEGIN;

  double posFrac=0;
  unsigned int posInt=0;
  double factor=sRate/tRate;
  float* cubicTable=DivFilterTables::getCubicTable();

  if (depth==DIV_SAMPLE_DEPTH_16BIT) {
    for (int i=0; i<finalCount; i++) {
      unsigned int n=((unsigned int)(posFrac*1024.0))&1023;
      float* t=&cubicTable[n<<2];
      float s0=(posInt<1)?0:oldData16[posInt-1];
      float s1=(posInt>=samples)?0:oldData16[posInt];
      float s2=(posInt+1>=samples)?((loopStart>=0 && loopStart<(int)samples)?oldData16[loopStart]:0):oldData16[posInt+1];
      float s3=(posInt+2>=samples)?((loopStart>=0 && loopStart<(int)samples)?oldData16[loopStart]:0):oldData16[posInt+2];

      float result=s0*t[0]+s1*t[1]+s2*t[2]+s3*t[3];
      if (result<-32768) result=-32768;
      if (result>32767) result=32767;
      data16[i]=result;

      posFrac+=factor;
      while (posFrac>=1.0) {
        posFrac-=1.0;
        posInt++;
      }
    }
  } else if (depth==DIV_SAMPLE_DEPTH_8BIT) {
    for (int i=0; i<finalCount; i++) {
      unsigned int n=((unsigned int)(posFrac*1024.0))&1023;
      float* t=&cubicTable[n<<2];
      float s0=(posInt<1)?0:oldData8[posInt-1];
      float s1=(posInt>=samples)?0:oldData8[posInt];
      float s2=(posInt+1>=samples)?((loopStart>=0 && loopStart<(int)samples)?oldData8[loopStart]:0):oldData8[posInt+1];
      float s3=(posInt+2>=samples)?((loopStart>=0 && loopStart<(int)samples)?oldData8[loopStart]:0):oldData8[posInt+2];

      float result=s0*t[0]+s1*t[1]+s2*t[2]+s3*t[3];
      if (result<-128) result=-128;
      if (result>127) result=127;
      data8[i]=result;

      posFrac+=factor;
      while (posFrac>=1.0) {
        posFrac-=1.0;
        posInt++;
      }
    }
  }

  RESAMPLE_END;
  return true;
}

bool DivSample::resampleBlep(double sRate, double tRate) {
  RESAMPLE_BEGIN;

  double posFrac=0;
  unsigned int posInt=0;
  double factor=tRate/sRate;
  float* sincITable=DivFilterTables::getSincIntegralTable();

  float* floatData=new float[finalCount];
  memset(floatData,0,finalCount*sizeof(float));

  if (depth==DIV_SAMPLE_DEPTH_16BIT) {
    memset(data16,0,finalCount*sizeof(short));
    for (int i=0; i<finalCount; i++) {
      if (posInt<samples) {
        data16[i]=oldData16[posInt];
      }
      
      posFrac+=1.0;
      while (posFrac>=1.0) {
        unsigned int n=((unsigned int)(posFrac*8192.0))&8191;
        posFrac-=factor;
        posInt++;

        float* t1=&sincITable[(8191-n)<<3];
        float* t2=&sincITable[n<<3];
        float delta=oldData16[posInt]-oldData16[posInt-1];

        for (int j=0; j<8; j++) {
          if (i-j>0) {
            floatData[i-j]+=t1[j]*-delta;
          }
          if (i+j+1<finalCount) {
            floatData[i+j+1]+=t2[j]*delta;
          }
        }
      }
    }
    for (int i=0; i<finalCount; i++) {
      float result=floatData[i]+data16[i];
      if (result<-32768) result=-32768;
      if (result>32767) result=32767;
      data16[i]=round(result);
    }
  } else if (depth==DIV_SAMPLE_DEPTH_8BIT) {
    memset(data8,0,finalCount);
    for (int i=0; i<finalCount; i++) {
      if (posInt<samples) {
        data8[i]=oldData8[posInt];
      }
      
      posFrac+=1.0;
      while (posFrac>=1.0) {
        unsigned int n=((unsigned int)(posFrac*8192.0))&8191;
        posFrac-=factor;
        posInt++;

        float* t1=&sincITable[(8191-n)<<3];
        float* t2=&sincITable[n<<3];
        float delta=oldData8[posInt]-oldData8[posInt-1];

        for (int j=0; j<8; j++) {
          if (i-j>0) {
            floatData[i-j]+=t1[j]*-delta;
          }
          if (i+j+1<finalCount) {
            floatData[i+j+1]+=t2[j]*delta;
          }
        }
      }
    }
    for (int i=0; i<finalCount; i++) {
      float result=floatData[i]+data8[i];
      if (result<-128) result=-128;
      if (result>127) result=127;
      data8[i]=round(result);
    }
  }
  delete[] floatData;

  RESAMPLE_END;
  return true;
}

bool DivSample::resampleSinc(double sRate, double tRate) {
  RESAMPLE_BEGIN;

  double posFrac=0;
  unsigned int posInt=0;
  double factor=sRate/tRate;
  float* sincTable=DivFilterTables::getSincTable();
  float s[16];

  memset(s,0,16*sizeof(float));

  if (depth==DIV_SAMPLE_DEPTH_16BIT) {
    for (int i=0; i<finalCount+8; i++) {
      unsigned int n=((unsigned int)(posFrac*8192.0))&8191;
      float result=0;
      float* t1=&sincTable[(8191-n)<<3];
      float* t2=&sincTable[n<<3];
      for (int j=0; j<8; j++) {
        result+=s[j]*t2[7-j];
        result+=s[8+j]*t1[j];
      }
      if (result<-32768) result=-32768;
      if (result>32767) result=32767;
      if (i>=8) {
        data16[i-8]=result;
      }
      
      posFrac+=factor;
      while (posFrac>=1.0) {
        posFrac-=1.0;
        posInt++;

        for (int j=0; j<15; j++) s[j]=s[j+1];
        s[15]=(posInt>=samples)?0:oldData16[posInt];
      }
    }
  } else if (depth==DIV_SAMPLE_DEPTH_8BIT) {
    for (int i=0; i<finalCount+8; i++) {
      unsigned int n=((unsigned int)(posFrac*8192.0))&8191;
      float result=0;
      float* t1=&sincTable[(8191-n)<<3];
      float* t2=&sincTable[n<<3];
      for (int j=0; j<8; j++) {
        result+=s[j]*t2[7-j];
        result+=s[8+j]*t1[j];
      }
      if (result<-128) result=-128;
      if (result>127) result=127;
      if (i>=8) {
        data8[i-8]=result;
      }
      
      posFrac+=factor;
      while (posFrac>=1.0) {
        posFrac-=1.0;
        posInt++;

        for (int j=0; j<15; j++) s[j]=s[j+1];
        s[15]=(posInt>=samples)?0:oldData8[posInt];
      }
    }
  }

  RESAMPLE_END;
  return true;
}

bool DivSample::resample(double sRate, double tRate, int filter) {
  if (depth!=DIV_SAMPLE_DEPTH_8BIT && depth!=DIV_SAMPLE_DEPTH_16BIT) return false;
  if (tRate<100) return false;
  switch (filter) {
    case DIV_RESAMPLE_NONE:
      return resampleNone(sRate,tRate);
      break;
    case DIV_RESAMPLE_LINEAR:
      return resampleLinear(sRate,tRate);
      break;
    case DIV_RESAMPLE_CUBIC:
      return resampleCubic(sRate,tRate);
      break;
    case DIV_RESAMPLE_BLEP:
      return resampleBlep(sRate,tRate);
      break;
    case DIV_RESAMPLE_SINC:
      return resampleSinc(sRate,tRate);
      break;
    case DIV_RESAMPLE_BEST:
      if (tRate>sRate) {
        return resampleSinc(sRate,tRate);
      } else {
        return resampleBlep(sRate,tRate);
      }
      break;
  }
  return false;
}

#define NOT_IN_FORMAT(x) (depth!=x && formatMask&(1U<<(unsigned int)x))

union IntFloat {
  unsigned int i;
  float f;
};

const short c219Table[256]={
  0, 32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448, 480,
  512, 576, 640, 704, 768, 832, 896, 960, 1024, 1152, 1280, 1408, 1536, 1664, 1792, 1920,
  2048, 2176, 2304, 2432, 2560, 2688, 2816, 2944, 3072, 3200, 3328, 3456, 3584, 3712, 3840, 3968,
  4096, 4352, 4608, 4864, 5120, 5376, 5632, 5888, 6144, 6400, 6656, 6912, 7168, 7424, 7680, 7936,
  8192, 8448, 8704, 8960, 9216, 9472, 9728, 9984, 10240, 10496, 10752, 11008, 11264, 11520, 11776, 12032,
  12288, 12544, 12800, 13056, 13312, 13568, 13824, 14080, 14336, 14592, 14848, 15104, 15360, 15616, 15872, 16128,
  16384, 16640, 16896, 17152, 17408, 17920, 18432, 18944, 19456, 19968, 20480, 20992, 21504, 22016, 22528, 23040,
  23552, 24064, 24576, 25088, 25600, 26112, 26624, 27136, 27648, 28160, 28672, 29184, 29696, 30208, 30720, 31232,
  -32, -64, -96, -128, -160, -192, -224, -256, -288, -320, -352, -384, -416, -448, -480, -512,
  -544, -608, -672, -736, -800, -864, -928, -992, -1056, -1184, -1312, -1440, -1568, -1696, -1824, -1952,
  -2080, -2208, -2336, -2464, -2592, -2720, -2848, -2976, -3104, -3232, -3360, -3488, -3616, -3744, -3872, -4000,
  -4128, -4384, -4640, -4896, -5152, -5408, -5664, -5920, -6176, -6432, -6688, -6944, -7200, -7456, -7712, -7968,
  -8224, -8480, -8736, -8992, -9248, -9504, -9760, -10016, -10272, -10528, -10784, -11040, -11296, -11552, -11808, -12064,
  -12320, -12576, -12832, -13088, -13344, -13600, -13856, -14112, -14368, -14624, -14880, -15136, -15392, -15648, -15904, -16160,
  -16416, -16672, -16928, -17184, -17440, -17952, -18464, -18976, -19488, -20000, -20512, -21024, -21536, -22048, -22560, -23072,
  -23584, -24096, -24608, -25120, -25632, -26144, -26656, -27168, -27680, -28192, -28704, -29216, -29728, -30240, -30752, -31264
};

unsigned char c219HighBitPos[16]={
  0, 0, 0, 0, 0, 0, 0, 0, 0, 16, 24, 24, 48, 48, 48, 48
};

unsigned char c219ShiftToVal[16]={
  5, 5, 5, 5, 5, 5, 5, 5, 5,  6,  7,  7,  8,  8,  8,  8
};

signed char adpcmKTable[16]={
  0, 1, 2, 4, 8, 16, 32, 64, -128, -64, -32, -16, -8, -4, -2, -1
};

// ---------------------------------------------------------------------------
// FCE-DPCM codec (Roland GP wave ROM format, stored form)
//
// Stored layout in DivSample::dataFCE:
//   u32 deltaCount (little-endian) - one 8-bit signed DPCM delta per sample
//   s8  deltas[deltaCount]
//   u8  exponents[(deltaCount+15)/16] - one 4-bit scale per 16-delta block
//
// Quantization scale per block (exponent nibble n):
//   n = 0..10 -> 2^(n+1), n = 15 -> 1
// Looped streams use CIRCULAR deltas: the wrap step (from the last loop
// position back to loopStart) lives AT loopStart, so the loop sum is exactly
// zero and the hardware can jump there forever. This matches the chip's
// "jump lands exactly on AddrLoop" behavior.
//
// The chip's DPCM step is: accum += inc(delta*scale), where
// inc(x) = (x>>1)+(x&1) (its addclip20 fold - see renderVoice in
// platform/sound/gp/gp.cpp). The delta sum of a loop pass is therefore
// doubled in the accumulator and each term rounded, so the plain delta sum
// being 0 is NOT enough for a seamless loop: the sum of the folded terms
// must be 0 as well. Keeping every loop block at an even scale (>= 2) makes
// every term even, inc(x) = x/2 exactly, and both sums close together -
// the stored stream decodes to the sample and the chip's accumulator comes
// back to exactly where it started on every pass. Blocks that would have to
// quantize at scale 1 are bumped to 2 (their deltas are small; the doubled
// step is inaudible), and the loop region is closed at its natural scales
// instead of the old forced scale-1 "closure block" (which could not close
// loud loops at all and destroyed the block it landed on - the source of
// the accumulated DC the user reported with a saw-wave loop).
// ---------------------------------------------------------------------------

// How an FCE-DPCM stream is laid out around its loop (see the FCE branch of
// DivSample::render() for the reasoning):
//   FCE_LAYOUT_PLAIN - one delta per sample, nothing inserted, correction (if
//                      any) in the loop's last delta
//   FCE_LAYOUT_LEAD  - one never-played lead delta in front of the sample
//   FCE_LAYOUT_SEAM  - one seam sample inserted at the loop start
#define FCE_LAYOUT_PLAIN 0
#define FCE_LAYOUT_LEAD  1
#define FCE_LAYOUT_SEAM  2

static inline int fceScaleToNibble(int scale) {
  if (scale<=1) return 15;
  int n=0;
  while (scale>2 && n<10) {
    scale>>=1;
    n++;
  }
  return n;
}

static inline int fceNibbleToScale(int nib) {
  if (nib==15) return 1;
  if (nib>10) nib=10;
  return 1<<(nib+1);
}

// `targets` = desired accumulator values (one per stored position).
// Quantization is error-feedback (bounded tracking error) with per-16-sample
// block scales; for looped streams the loop region is closed so that BOTH
//   sum(delta*scale)        (what fceDecode plays back) and
//   sum(inc(delta*scale))   (what the chip's DPCM accumulator adds per pass)
// are exactly 0 over [loopStart, count).
static inline int fceFoldInc(int64_t x) {
  // the chip's addclip20(accum, x>>1, x&1) step: x>>1 plus the carry bit.
  // Arithmetic shift: this is floor((x+1)/2) for negative x too.
  return (int)((x>>1)+(x&1));
}
static void fceEncode(int* targets, unsigned int count, bool looped,
                      unsigned int loopStart, unsigned int loopEnd, int layout,
                      std::vector<unsigned char>& deltas,
                      std::vector<unsigned char>& nibbles) {
  if (count==0) {
    deltas.clear();
    nibbles.clear();
    return;
  }
  unsigned int blocks=(count+15)>>4;
  deltas.assign(count,0);
  nibbles.assign(blocks,0);
  bool loopRegion=looped && loopStart<count;

  // 1. ideal deltas
  // targets[] is the accumulator value wanted at every stream position, and
  // loopStart/loopEnd are the loop's bounds in STREAM coordinates (exclusive
  // end). ideal[0] is always the key-on start: the accumulator begins at 0, so
  // the first delta must build the first target, whatever the layout is.
  //
  // The LEAD layout's free lead delta has to carry the loop's exit value, and
  // that changes targets[0] - so it must be settled BEFORE the ideal deltas are
  // derived from targets[], or ideal[1] would still be the step from the old
  // targets[0] and the whole sample would come out shifted.
  if (loopRegion && layout==FCE_LAYOUT_LEAD && loopStart==1 && loopEnd>=1) {
    targets[0]=targets[loopEnd-1];
  }
  std::vector<int> ideal(count,0);
  if (loopRegion) {
    ideal[0]=targets[0]; // key-on start (accum 0 -> targets[0])
    for (unsigned int i=1; i<count; i++) ideal[i]=targets[i]-targets[i-1];
    // Closing the loop: the chip's accumulator is never reset when the play
    // pointer jumps from AddrEnd back to AddrLoop, so every pass decodes
    // identically iff the loop's deltas sum to zero. Where the correction goes
    // depends on the layout (see the FCE branch of DivSample::render()):
    if (layout==FCE_LAYOUT_SEAM) {
      // the seam sample already holds the loop's exit value at loopStart, so
      // the wrap step goes in the loop's FIRST delta - which is why the seam is
      // inserted there and why the loop proper starts one position later
      // (loopStart here is already the first delta of the loop proper).
      // NOTE: the loop's last position is loopEnd-1, NOT count-1 - the stream
      // may carry trailing padding deltas that are never played.
      ideal[loopStart]=targets[loopStart]-targets[loopEnd-1];
    } else if (layout==FCE_LAYOUT_LEAD) {
      // the lead delta sits at stream position 0 and is never played, so it can
      // be anything at all: it already carries the loop's exit value (settled
      // above, before the ideal deltas were derived) and nothing is bent in the
      // played waveform - the loop closes by construction.
    } else {
      // FCE_LAYOUT_PLAIN: bend the loop's LAST delta, the one place where a
      // correction affects a single sample. corr is small by construction here,
      // so this stays below the noise floor. Note that bending any EARLIER
      // delta would shift the accumulator - and therefore the whole decoded
      // loop - from that position onwards.
      unsigned int loopLast=loopEnd-1;
      if (loopLast>=1 && loopLast<count) {
        int prev=(loopStart>=1)?targets[loopStart-1]:0;
        ideal[loopLast]=prev-targets[loopLast-1];
      }
    }
  } else {
    ideal[0]=targets[0]; // key-on start (accum 0 -> targets[0])
    for (unsigned int i=1; i<count; i++) ideal[i]=targets[i]-targets[i-1];
  }

  // 2. per-block scales from ideal delta magnitudes
  std::vector<int> scale(blocks,1);
  std::vector<int> blockMax(blocks,0);
  for (unsigned int b=0; b<blocks; b++) {
    unsigned int base=b*16;
    unsigned int n=MIN(16u,count-base);
    int m=1;
    for (unsigned int k=0; k<n; k++) {
      int d=ideal[base+k];
      if (d<0) d=-d;
      if (d>m) m=d;
    }
    blockMax[b]=m;
    int s=1;
    while (s<2048 && m>127*s) s<<=1;
    scale[b]=s;
  }

  // 3. looped: every block that touches the loop region must have an EVEN
  // scale (>= 2) so each delta*scale is even and the chip's folded
  // increment is exactly half of it - then closing the plain loop sum to 0
  // closes the chip's accumulator sum too. Also re-check that no loop delta
  // would rail at +/-127 at its scale (the old forced scale-1 closure block
  // did exactly that and destroyed the block it landed on); doubling the
  // scale of an over-driven loop block costs at most one extra bit of
  // quantization error and only happens when it is really needed.
  if (loopRegion) {
    unsigned int bLast=(loopEnd>0)?((loopEnd-1)>>4):0;
    for (unsigned int b=loopStart>>4; b<=bLast && b<blocks; b++) {
      if (scale[b]<2) scale[b]=2;
      while (scale[b]<2048 && blockMax[b]>127*scale[b]) scale[b]<<=1;
    }
  }

  // 4. error-feedback quantization
  {
    int e=0;
    for (unsigned int i=0; i<count; i++) {
      unsigned int b=i>>4;
      if (looped && i==loopStart && loopStart>0) e=0; // fresh state at loop entry (wrap slot = the seam)
      int s=scale[b];
      int x=ideal[i]+e;
      int q;
      if (x>=0) q=(x+s/2)/s;
      else q=-((-x+s/2)/s);
      if (q>127) q=127;
      if (q<-127) q=-127;
      deltas[i]=(unsigned char)(q&0xff);
      e=x-q*s;
    }
  }

  // 5. close the loop sums exactly, at the blocks' natural scales. The closed
  // region is [loopStart, loopEnd) - the positions the chip actually repeats:
  // it plays up to AddrEnd and then jumps back to AddrLoop, and the platform
  // points those two registers at the loop's last and first delta. The loop sum is
  // a multiple of the smallest loop scale, so it can be walked to 0 with +/-1
  // delta steps on the finest blocks; every step changes the decoded sum by
  // scale and the chip's folded sum by scale/2 (even), so both land on
  // exactly 0 together. Sweeps run until both sums are 0 (bounded; a loop
  // with no headroom left cannot be closed further).
  if (loopRegion && loopEnd>loopStart) {
    int64_t sum=0;
    int64_t csum=0;
    for (unsigned int i=loopStart; i<loopEnd; i++) {
      int64_t d=(int64_t)scale[i>>4]*(signed char)deltas[i];
      sum+=d;
      csum+=fceFoldInc(d);
    }
    for (int sweep=0; sweep<16 && (sum!=0 || csum!=0); sweep++) {
      for (unsigned int i=loopStart; i<loopEnd && (sum!=0 || csum!=0); i++) {
        signed char q=(signed char)deltas[i];
        int64_t step=scale[i>>4];
        int64_t d0=step*q;
        int64_t inc0=fceFoldInc(d0);
        // prefer moving in the direction that reduces both sums
        for (int dir=-1; dir<=1; dir+=2) {
          int64_t q2=(int64_t)q+dir;
          if (q2<-127 || q2>127) continue;
          int64_t d1=step*q2;
          int64_t inc1=fceFoldInc(d1);
          int64_t nsum=sum+(d1-d0);
          int64_t ncsum=csum+(inc1-inc0);
          // accept if it does not make either sum worse and improves the
          // total; the strict-improvement test guarantees termination.
          if ((llabs(nsum)+llabs(ncsum))<(llabs(sum)+llabs(csum)) ||
              (nsum==0 && ncsum==0)) {
            deltas[i]=(unsigned char)(q2&0xff);
            sum=nsum;
            csum=ncsum;
            break;
          }
        }
      }
    }
  }

  // 6. nibble table
  for (unsigned int b=0; b<blocks; b++) {
    nibbles[b]=(unsigned char)fceScaleToNibble(scale[b]);
  }
}

// Decode a stored FCE-DPCM stream for DISPLAY: `count` values starting at
// the sample's own first sample, skipping a never-played lead delta in front
// of the stream (`lead`) and the seam sample at `seamPos` (0 = none). The
// accumulator is carried across both skipped positions exactly as the chip
// does, so what is drawn is what the sample actually contains - never an
// inserted sample.
static void fceDecodeDisplay(const unsigned char* fce, unsigned int fceLen,
                             short* out, unsigned int count,
                             unsigned int lead, unsigned int seamPos,
                             unsigned int hasSeam) {
  unsigned int n=0;
  if (fceLen>=4) {
    n=(unsigned int)fce[0]|((unsigned int)fce[1]<<8)|((unsigned int)fce[2]<<16)|((unsigned int)fce[3]<<24);
    if (4+n+((n+15)/16)>fceLen) {
      n=0;
      if (fceLen>4) n=(fceLen-4)*16/17;
    }
  }
  const signed char* deltas=(const signed char*)(fce+4);
  const unsigned char* nibbles=fce+4+n;
  int accum=0;
  unsigned int out_i=0;
  unsigned int pos=0;
  for (; pos<n && out_i<count; pos++) {
    int scale=fceNibbleToScale(nibbles[pos>>4]&15);
    accum+=((int)deltas[pos])*scale;
    if (accum>524287) accum=524287;
    if (accum<-524288) accum=-524288;
    bool skipped=(pos<lead)||(hasSeam && pos==seamPos);
    if (skipped) continue;
    int v=accum>>2;
    if (v>32767) v=32767;
    if (v<-32768) v=-32768;
    out[out_i]=(short)v;
    out_i++;
  }
  for (; out_i<count; out_i++) {
    int v=accum>>2;
    if (v>32767) v=32767;
    if (v<-32768) v=-32768;
    out[out_i]=(short)v;
  }
}

// Decode a stored FCE-DPCM stream to 16-bit PCM (accumulator/4).
static void fceDecode(const unsigned char* fce, unsigned int fceLen,
                      short* out, unsigned int count) {
  unsigned int n=0;
  if (fceLen>=4) {
    n=(unsigned int)fce[0]|((unsigned int)fce[1]<<8)|((unsigned int)fce[2]<<16)|((unsigned int)fce[3]<<24);
    if (4+n+((n+15)/16)>fceLen) {
      n=0;
      if (fceLen>4) n=(fceLen-4)*16/17;
    }
  }
  const signed char* deltas=(const signed char*)(fce+4);
  const unsigned char* nibbles=fce+4+n;
  int accum=0;
  for (unsigned int i=0; i<count; i++) {
    if (i<n) {
      int scale=fceNibbleToScale(nibbles[i>>4]&15);
      accum+=((int)deltas[i])*scale;
      if (accum>524287) accum=524287;
      if (accum<-524288) accum=-524288;
    }
    int v=accum>>2;
    if (v>32767) v=32767;
    if (v<-32768) v=-32768;
    out[i]=(short)v;
  }
}

void DivSample::render(unsigned int formatMask) {
  // step 1: convert to 16-bit if needed
  if (depth!=DIV_SAMPLE_DEPTH_16BIT) {
    if (!initInternal(DIV_SAMPLE_DEPTH_16BIT,samples)) return;
    switch (depth) {
      case DIV_SAMPLE_DEPTH_1BIT: // 1-bit
        for (unsigned int i=0; i<samples; i++) {
          data16[i]=((data1[i>>3]>>(i&7))&1)?0x7fff:-0x7fff;
        }
        break;
      case DIV_SAMPLE_DEPTH_1BIT_DPCM: { // DPCM
        int accum=0;
        for (unsigned int i=0; i<samples; i++) {
          accum+=((dataDPCM[i>>3]>>(i&7))&1)?1:-1;
          if (accum>63) accum=63;
          if (accum<-64) accum=-64;
          data16[i]=accum*512;
        }
        break;
      }
      case DIV_SAMPLE_DEPTH_YMZ_ADPCM: // YMZ ADPCM
        ymz_decode(dataZ,data16,samples);
        break;
      case DIV_SAMPLE_DEPTH_QSOUND_ADPCM: // QSound ADPCM
        bs_decode(dataQSoundA,data16,samples);
        break;
      case DIV_SAMPLE_DEPTH_ADPCM_A: // ADPCM-A
        yma_decode(dataA,data16,samples);
        break;
      case DIV_SAMPLE_DEPTH_ADPCM_B: // ADPCM-B
        ymb_decode(dataB,data16,samples);
        break;
      case DIV_SAMPLE_DEPTH_ADPCM_K: { // K05 ADPCM
        signed char s=0;
        for (unsigned int i=0; i<samples; i++) {
          unsigned char nibble=dataK[i>>1];
          if (i&1) { // TODO: is this right?
            nibble>>=4;
          } else {
            nibble&=15;
          }
          s+=adpcmKTable[nibble];
          data16[i]=s<<8;
        }
        break;
      }
      case DIV_SAMPLE_DEPTH_8BIT: // 8-bit PCM
        for (unsigned int i=0; i<samples; i++) {
          data16[i]=data8[i]<<8;
        }
        break;
      case DIV_SAMPLE_DEPTH_BRR: // BRR
        brrDecode(dataBRR,data16,lengthBRR,brrEmphasis);
        break;
      case DIV_SAMPLE_DEPTH_VOX: // VOX
        oki_decode(dataVOX,data16,samples);
        break;
      case DIV_SAMPLE_DEPTH_MULAW: // 8-bit µ-law PCM
        for (unsigned int i=0; i<samples; i++) {
          IntFloat s;
          s.i=(dataMuLaw[i]^0xff);
          s.i=0x3f800000+(((s.i<<24)&0x80000000)|((s.i&0x7f)<<19));
          data16[i]=(short)(s.f*128.0f);
        }
        break;
      case DIV_SAMPLE_DEPTH_C219: // 8-bit C219 "μ-law" PCM
        for (unsigned int i=0; i<samples; i++) {
          data16[i]=c219Table[dataC219[i]&0x7f];
          if (dataC219[i]&0x80) data16[i]=-data16[i];
        }
        break;
      case DIV_SAMPLE_DEPTH_IMA_ADPCM: // IMA ADPCM
        if (adpcm_decode_block(data16,dataIMA,lengthIMA,samples)==0) logE("oh crap!");
        break;
      case DIV_SAMPLE_DEPTH_12BIT: // 12-bit PCM (MultiPCM)
        for (unsigned int i=0, j=0; i<samples; i+=2, j+=3) {
          data16[i+0]=(data12[j+0]<<8)|((data12[j+1]<<4)&0xf0);
          if (i+1<samples) {
            data16[i+1]=(data12[j+2]<<8)|(data12[j+1]&0xf0);
          }
        }
        break;
      case DIV_SAMPLE_DEPTH_4BIT: {
        unsigned short nibble=0;
        for (unsigned int i=0; i<samples; i++) {
          if (i&1) {
            nibble=data4[i>>1]&0xf;
          } else {
            nibble=data4[i>>1]>>4;
          }
          data16[i]=((nibble<<12)|(nibble<<8)|(nibble<<4)|nibble)^0x8000;
        }
        break;
      }
      case DIV_SAMPLE_DEPTH_FCE_DPCM: // FCE-DPCM (Roland GP)
        {
          // The waveform the editor draws is ALWAYS the sample the user gave:
          // `samples` values starting at the sample's own first sample. The
          // stored stream may carry a never-played lead delta in front of the
          // sample (FCE_LAYOUT_LEAD) or a seam sample at the loop start
          // (FCE_LAYOUT_SEAM); both are skipped here, so nothing inserted into
          // the encoding ever shows up as an extra sample or as a spike at the
          // loop start. The layout is remembered on the sample itself; streams
          // written by older builds (whose delta count equals `samples`) fall
          // back to "nothing inserted".
          unsigned int dc=0;
          if (lengthFCE>=4) dc=(unsigned int)dataFCE[0]|((unsigned int)dataFCE[1]<<8)|
                                 ((unsigned int)dataFCE[2]<<16)|((unsigned int)dataFCE[3]<<24);
          unsigned int lead=0,seamPos=0,hasSeam=0;
          if (fceLayout==FCE_LAYOUT_SEAM) {
            // NOTE: the seam can sit at stream position 0 - a whole-sample loop
            // (loopStart 0) inserts it exactly there, and that is the reported
            // "лишний сэмпл в начале цикла". Hence an explicit flag rather than
            // testing seamPos>0.
            seamPos=(loopStart>=0)?(unsigned int)loopStart:0;
            hasSeam=1;
          } else if (dc>samples && dc-samples<=5) {
            lead=1;
          }
          fceDecodeDisplay(dataFCE,lengthFCE,data16,samples,lead,seamPos,hasSeam);
        }
        break;
      case DIV_SAMPLE_DEPTH_LA32: { // LA32 wave ROM pairs (Roland LA32)
        // stored form is exactly the chip's wave ROM format: 2 bytes per
        // sample, first byte = sign<<7 | (log>>6)&7f, second byte =
        // ((log>>13)&1)<<6 | (log&3f), amplitude proportional to
        // 2^(log/1024); log 0 is silence. Decoding inverts the encoder
        // below (the same law the LA32 platform uses to build its ROM),
        // so the waveform the editor draws is the one the chip plays.
        for (unsigned int i=0; i<samples; i++) {
          unsigned char b0=dataLA32[i*2], b1=dataLA32[i*2+1];
          unsigned int lg=((b0&0x7f)<<6)|(b1&0x3f)|(((b1>>6)&1)<<13);
          int v=0;
          if (lg>0) {
            v=(int)lround(32767.0*pow(2.0,((double)lg-16383.0)/1024.0));
            if (v>32767) v=32767;
            if (b0&0x80) v=-v;
          }
          data16[i]=(short)v;
        }
        break;
      }
      case DIV_SAMPLE_DEPTH_LDPCM: { // LDPCM deltas (Roland XP/LP)
        // one stored byte per sample; the waveform is pred*16 with
        // pred integrating the byte deltas from zero - exactly what
        // the encoders target, so the editor draws what the chip
        // plays
        int pred=0;
        unsigned int n=lengthLDPCM<samples?lengthLDPCM:samples;
        for (unsigned int i=0; i<samples; i++) {
          if (i<n) {
            int8_t b=(int8_t)dataLDPCM[i];
            int sign=b<0?-1:1;
            int v=b<0?-b:b;
            int sh=v>>4;
            v&=15;
            pred+=sign*(sh?((16+v)<<(sh-1)):v);
          }
          int out=pred*16;
          if (out>32767) out=32767;
          if (out<-32768) out=-32768;
          data16[i]=(short)out;
        }
        break;
      }
      default:
        return;
    }
  }

  // step 2: render to other formats
  if (NOT_IN_FORMAT(DIV_SAMPLE_DEPTH_1BIT)) { // 1-bit
    if (!initInternal(DIV_SAMPLE_DEPTH_1BIT,samples)) return;
    for (unsigned int i=0; i<samples; i++) {
      if (data16[i]>0) {
        data1[i>>3]|=1<<(i&7);
      }
    }
  }
  if (NOT_IN_FORMAT(DIV_SAMPLE_DEPTH_1BIT_DPCM)) { // DPCM
    if (!initInternal(DIV_SAMPLE_DEPTH_1BIT_DPCM,samples)) return;
    int accum=63;
    int next=63;
    
    for (unsigned int i=0; (i<samples && (i>>3)<lengthDPCM); i++) {
      next=((unsigned short)(data16[i]^0x8000))>>9;
      if (next>accum) {
        dataDPCM[i>>3]|=1<<(i&7);
        accum++;
      } else {
        dataDPCM[i>>3]&=~(1<<(i&7));
        accum--;
      }
      if (accum<0) accum=0;
      if (accum>127) accum=127;
    }
  }
  if (NOT_IN_FORMAT(DIV_SAMPLE_DEPTH_YMZ_ADPCM)) { // YMZ ADPCM
    if (!initInternal(DIV_SAMPLE_DEPTH_YMZ_ADPCM,samples)) return;
    ymz_encode(data16,dataZ,(samples+7)&(~0x7));
  }
  if (NOT_IN_FORMAT(DIV_SAMPLE_DEPTH_QSOUND_ADPCM)) { // QSound ADPCM
    if (!initInternal(DIV_SAMPLE_DEPTH_QSOUND_ADPCM,samples)) return;
    bs_encode(data16,dataQSoundA,samples);
  }
  // TODO: pad to 256.
  if (NOT_IN_FORMAT(DIV_SAMPLE_DEPTH_ADPCM_A)) { // ADPCM-A
    if (!initInternal(DIV_SAMPLE_DEPTH_ADPCM_A,samples)) return;
    yma_encode(data16,dataA,(samples+511)&(~0x1ff));
  }
  if (NOT_IN_FORMAT(DIV_SAMPLE_DEPTH_ADPCM_B)) { // ADPCM-B
    if (!initInternal(DIV_SAMPLE_DEPTH_ADPCM_B,samples)) return;
    ymb_encode(data16,dataB,(samples+511)&(~0x1ff));
  }
  if (NOT_IN_FORMAT(DIV_SAMPLE_DEPTH_ADPCM_K)) { // K05 ADPCM
    if (!initInternal(DIV_SAMPLE_DEPTH_ADPCM_K,samples)) return;
    signed char accum=0;
    unsigned char out=0;
    for (unsigned int i=0; i<samples; i++) {
      signed char target=data16[i]>>8;
      short delta=target-accum;
      unsigned char next=0;

      if (delta!=0) {
        int b=bsr((delta>=0)?delta:-delta);
        if (delta>=0) {
          if (b>7) b=7;
          next=b&15;

          // test previous
          if (next>1) {
            const signed char t1=accum+adpcmKTable[next];
            const signed char t2=accum+adpcmKTable[next-1];
            const signed char d1=((t1-target)<0)?(target-t1):(t1-target);
            const signed char d2=((t2-target)<0)?(target-t2):(t2-target);

            if (d2<d1) next--;
          }
        } else {
          if (b>8) b=8;
          next=(16-b)&15;

          // test next
          if (next<15) {
            const signed char t1=accum+adpcmKTable[next];
            const signed char t2=accum+adpcmKTable[next+1];
            const signed char d1=((t1-target)<0)?(target-t1):(t1-target);
            const signed char d2=((t2-target)<0)?(target-t2):(t2-target);

            if (d2<d1) next++;
          }
        }

        /*if (accum+adpcmKTable[next]>=128 || accum+adpcmKTable[next]<-128) {
          if (delta>=0) {
            next--;
          } else {
            next++;
            if (next>15) next=15;
          }
        }*/
      }

      out>>=4;
      out|=next<<4;
      accum+=adpcmKTable[next];

      if (i&1) {
        dataK[i>>1]=out;
        out=0;
      }
    }
  }
  if (NOT_IN_FORMAT(DIV_SAMPLE_DEPTH_8BIT)) { // 8-bit PCM
    if (!initInternal(DIV_SAMPLE_DEPTH_8BIT,samples)) return;
    if (dither) {
      unsigned short lfsr=0x6438;
      unsigned short lfsr1=0x1283;
      signed char errorLast=0;
      signed char errorCur=0;
      for (unsigned int i=0; i<samples; i++) {
        signed char val=CLAMP(data16[i]+128,-32768,32767)>>8;
        errorLast=errorCur;
        errorCur=(val<<8)-data16[i];
        data8[i]=CLAMP(val-((((errorLast+errorCur)>>1)+(lfsr&0xff))>>8),-128,127);
        lfsr=(lfsr<<1)|(((lfsr>>1)^(lfsr>>2)^(lfsr>>4)^(lfsr>>15))&1);
        lfsr1=(lfsr1<<1)|(((lfsr1>>1)^(lfsr1>>2)^(lfsr1>>4)^(lfsr1>>15))&1);
      }
    } else {
      for (unsigned int i=0; i<samples; i++) {
        data8[i]=data16[i]>>8;
      }
    }
  }
  if (NOT_IN_FORMAT(DIV_SAMPLE_DEPTH_BRR)) { // BRR
    int sampleCount=isLoopable()?loopEnd:samples;
    if (sampleCount>(int)samples) sampleCount=samples;
    if (!initInternal(DIV_SAMPLE_DEPTH_BRR,sampleCount)) return;
    brrEncode(data16,dataBRR,sampleCount,loop?loopStart:-1,brrEmphasis,brrNoFilter);
  }
  if (NOT_IN_FORMAT(DIV_SAMPLE_DEPTH_FCE_DPCM)) { // FCE-DPCM (Roland GP)
    if (data16==NULL || samples<1) {
      // nothing to encode (e.g. a freshly created sample)
      if (!initInternal(DIV_SAMPLE_DEPTH_FCE_DPCM,0)) return;
    } else {
      bool fceLooped=isLoopable();
      // The chip never resets its DPCM accumulator when its play pointer jumps
      // from AddrEnd back to AddrLoop (DpcmAccum is cleared only while the
      // voice is inactive - see renderVoice in platform/sound/gp/gp.cpp), so
      // a loop decodes identically on every pass iff the loop's deltas sum to
      // zero. For a looped sample that means the accumulator after the loop's
      // last position must equal the accumulator just before the loop's first
      // delta. Let
      //     corr = targets[loopEnd-1] - targets[loopStart-1]   (targets[-1]=0)
      // be how far the source is from satisfying that on its own.
      //
      // corr == 0 is the normal, musical case - a loop that spans a whole
      // number of periods of a periodic waveform - and then NOTHING has to be
      // done at all: the stream is one delta per sample, no sample is inserted
      // anywhere, the sample keeps its length, the waveform the editor draws is
      // the one that was given and the audio is exact. This used to insert a
      // seam sample at the loop start unconditionally, which is the reported
      // "лишний сэмпл в начале цикла" - it added one sample even when the loop
      // already closed perfectly on its own.
      //
      // corr != 0 means the source's loop does not close by itself and
      // something has to give. Which is least audible depends on the case, so
      // three layouts are used:
      //   FCE_LAYOUT_LEAD  (loopStart 0): one lead delta in front of the
      //                    sample, never played, carries the correction.
      //                    Exact audio, no inserted sample anywhere.
      //   FCE_LAYOUT_PLAIN (0 < loopStart, small corr): the correction goes
      //                    into the loop's last delta, which is off by corr
      //                    but inserts nothing. Inaudible while corr is small.
      //   FCE_LAYOUT_SEAM (large corr): one seam sample is inserted at
      //                    loopStart so the loop itself stays exact and the
      //                    correction lands outside it. Audibly perfect, but
      //                    the first pass plays one extra sample - so it is
      //                    only used when the alternative would be a loud
      //                    glitch every single loop pass. The sample's length
      //                    and the drawn waveform stay the user's either way.
      unsigned int fceLoopStart=fceLooped?(unsigned int)loopStart:0;
      unsigned int fceLoopEnd=fceLooped?(unsigned int)loopEnd:0;
      int corr=0;
      int amp=1;
      if (fceLooped && fceLoopEnd>=1 && fceLoopEnd<=samples) {
        int tE=(int)data16[fceLoopEnd-1];
        tE*=4;
        int tL=0;
        if (fceLoopStart>=1 && fceLoopStart<=samples) {
          tL=(int)data16[fceLoopStart-1];
          tL*=4;
        }
        corr=tE-tL;   // in target units, i.e. 4x the PCM difference
        int mx=1;
        for (unsigned int i=0; i<samples; i++) {
          int v=(int)data16[i]; if (v<0) v=-v;
          if (v>mx) mx=v;
        }
        amp=mx;
      }
      int fceLayout=FCE_LAYOUT_PLAIN;
      if (fceLooped && corr!=0) {
        // The correction has to go somewhere. It cannot go in a delta that is
        // never played - such a delta contributes nothing to the DPCM
        // accumulator, which is why there is no "lead" layout. So either it
        // bends the loop's last delta (inside the loop, on every pass) or a
        // seam sample is inserted at loopStart so the loop itself stays exact
        // and the correction lands outside it, in the first pass only. Take the
        // bend while it is small enough to sit under the noise floor; above
        // that the seam is the audibly correct choice. corr is in target units
        // (4x the PCM difference), so compare it against the sample's own peak,
        // also in PCM units: "is the correction smaller than ~1.6% of the
        // loudest sample?"
        int c=corr/4; if (c<0) c=-c;
        fceLayout=(c*64<=amp)?FCE_LAYOUT_PLAIN:FCE_LAYOUT_SEAM;
      }
      unsigned int fceLead=0;
      unsigned int fceSeam=(fceLayout==FCE_LAYOUT_SEAM)?1:0;
      unsigned int fceCount=samples+fceLead+fceSeam;
      // The chip reads the exponent nibble for the loop's wrap-around taps from
      // the block just past the loop's last position, but it looks that nibble
      // up at the LINEAR address while it fetches the delta by walking the play
      // pointer. For that block to exist (and to be ours) the stream has to
      // reach four positions past the loop's end. Those are never played.
      if (fceLooped) {
        unsigned int need=fceLoopEnd+fceLead+fceSeam+4;
        if (need>fceCount) fceCount=need;
      }
      if (fceCount<1) fceCount=1;
      if (!initInternal(DIV_SAMPLE_DEPTH_FCE_DPCM,fceCount)) return;
      std::vector<int> fceTargets(fceCount,0);
      if (fceSeam) {
        // seam sample at the sample's loopStart, then the loop proper
        unsigned int src=(fceLoopEnd>0 && fceLoopEnd<=samples)?fceLoopEnd-1:0;
        for (unsigned int j=0; j<fceLoopStart && j<samples && j<fceCount; j++) {
          int v=(int)data16[j];
          fceTargets[j]=v*4;
        }
        if (fceLoopStart<fceCount) {
          int sv=(int)data16[src];
          fceTargets[fceLoopStart]=sv*4;
        }
        for (unsigned int j=fceLoopStart+1; j<fceCount && j-1<samples; j++) {
          int v=(int)data16[j-1];
          fceTargets[j]=v*4;
        }
      } else {
        for (unsigned int j=0; j<samples && j+fceLead<fceCount; j++) {
          int v=(int)data16[j];
          fceTargets[j+fceLead]=v*4;
        }
      }
      // The trailing padding deltas are never played, but they are still real
      // deltas in the stream, so they must not be steps down to zero: hold the
      // last sample's value across them and their deltas come out exactly 0.
      // (A zero target here put a -lastSample step into the stream, which both
      // widened the exponent nibble of the block it landed in and, once the
      // loop-closure sweep saw it, could push a real delta off by one step.)
      for (unsigned int j=0; j<fceCount; j++) {
        if (j>=samples+fceLead+fceSeam && j>0) {
          unsigned int src=samples+fceLead+fceSeam;
          if (src>0) src--;
          if (src>=fceCount) src=fceCount-1;
          fceTargets[j]=fceTargets[src];
        }
      }
      std::vector<unsigned char> fceDeltas, fceNibbles;
      unsigned int fceEncLoopStart=fceLooped?(fceLoopStart+fceLead+fceSeam):0;
      unsigned int fceEncLoopEnd=fceLooped?(fceLoopEnd+fceLead+fceSeam):0;
      fceEncode(fceTargets.data(),fceCount,fceLooped,fceEncLoopStart,fceEncLoopEnd,
                fceLayout,fceDeltas,fceNibbles);
      unsigned int fceBlocks=(fceCount+15)>>4;
      lengthFCE=4+fceCount+fceBlocks;
      dataFCE[0]=fceCount&0xff;
      dataFCE[1]=(fceCount>>8)&0xff;
      dataFCE[2]=(fceCount>>16)&0xff;
      dataFCE[3]=(fceCount>>24)&0xff;
      memcpy(dataFCE+4,fceDeltas.data(),fceCount);
      memcpy(dataFCE+4+fceCount,fceNibbles.data(),fceBlocks);
      // remember the layout so the display decode and renderSamples can follow
      // it exactly (the sample's own length is never touched)
      this->fceLayout=fceLayout;
      this->fceLead=fceLead;
      this->fceSeam=fceSeam;
    }
  }
  if (NOT_IN_FORMAT(DIV_SAMPLE_DEPTH_LA32)) { // LA32 wave ROM pairs (Roland LA32)
    if (!initInternal(DIV_SAMPLE_DEPTH_LA32,samples)) return;
    for (unsigned int i=0; i<samples; i++) {
      int m=data16[i];
      unsigned int lg=0;
      if (m!=0) {
        double v=16383.0+1024.0*(log(fabs((double)m)/32767.0)/log(2.0));
        if (v<0) v=0;
        if (v>16383) v=16383;
        lg=(unsigned int)lround(v);
      }
      dataLA32[i*2]=(unsigned char)((m<0?0x80:0)|((lg>>6)&0x7f));
      dataLA32[i*2+1]=(unsigned char)(((lg>>13)&1)<<6|(lg&0x3f));
    }
  }
  if (NOT_IN_FORMAT(DIV_SAMPLE_DEPTH_LDPCM)) { // LDPCM deltas (Roland XP/LP)
    if (!initInternal(DIV_SAMPLE_DEPTH_LDPCM,samples)) return;
    // greedy encoder with exact predictor feedback (the same law
    // the XP/LP platforms use to build their ROMs): targets are
    // the 16-bit PCM scaled to the 12-bit predictor range, and the
    // predictor is kept inside +-2047 (the chip accumulator is
    // pred<<6 in 18 bits; past that it sign-flips)
    const auto ldpcmDec=[](int8_t b) {
      int sign=b<0?-1:1;
      int v=b<0?-b:b;
      int sh=v>>4;
      v&=15;
      return sign*(sh?((16+v)<<(sh-1)):v);
    };
    const auto ldpcmEnc=[](int d) {
      int sign=d<0?-1:1;
      int mag=d<0?-d:d;
      int bestErr=1<<30;
      int bestByte=0;
      for (int s=0; s<=8; s++) {
        int m;
        int cand;
        if (s==0) {
          if (mag>15) continue;
          m=mag;
          cand=mag;
        } else {
          int unit=1<<(s-1);
          m=(int)lround((double)mag/(double)unit)-16;
          if (m<0) m=0;
          if (m>15) m=15;
          cand=(16+m)<<(s-1);
        }
        int byteMag=(s<<4)|m;
        if (sign>0&&byteMag>127) continue;
        if (sign<0&&byteMag>128) continue;
        int err=cand>mag?cand-mag:mag-cand;
        if (err<bestErr||(err==bestErr&&byteMag<bestByte)) {
          bestErr=err;
          bestByte=byteMag;
        }
      }
      return (int8_t)(sign*bestByte);
    };
    int pred=0;
    for (unsigned int i=0; i<samples; i++) {
      long t=lround((double)data16[i]/16.0);
      if (t>2047) t=2047;
      if (t<-2047) t=-2047;
      int want=(int)t-pred;
      int8_t b=ldpcmEnc(want);
      int dec=ldpcmDec(b);
      if (pred+dec>2047||pred+dec<-2047) {
        // rail fallback: closest in-range byte by brute force
        int best=0,bestErr=1<<30;
        for (int cand=-128; cand<=127; cand++) {
          int cd=ldpcmDec((int8_t)cand);
          int np=pred+cd;
          if (np>2047||np<-2047) continue;
          int err=cd>want?cd-want:want-cd;
          if (err<bestErr) {
            bestErr=err;
            best=cand;
          }
        }
        b=(int8_t)best;
        dec=ldpcmDec(b);
      }
      pred+=dec;
      dataLDPCM[i]=(unsigned char)b;
    }
  }
  if (NOT_IN_FORMAT(DIV_SAMPLE_DEPTH_VOX)) { // VOX
    if (!initInternal(DIV_SAMPLE_DEPTH_VOX,samples)) return;
    oki_encode(data16,dataVOX,samples);
  }
  if (NOT_IN_FORMAT(DIV_SAMPLE_DEPTH_MULAW)) { // µ-law
    if (!initInternal(DIV_SAMPLE_DEPTH_MULAW,samples)) return;
    for (unsigned int i=0; i<samples; i++) {
      IntFloat s;
      s.f=data16[i];
      s.i&=0x7fffffff;
      if (s.f>32639.0f) s.f=32639.0f;
      s.f/=128.0f;
      s.f+=1.0f;
      s.i-=0x3f800000;
      dataMuLaw[i]=(((data16[i]<0)?0x80:0)|(s.i&0x03f80000)>>19)^0xff;
    }
  }
  if (NOT_IN_FORMAT(DIV_SAMPLE_DEPTH_C219)) { // C219
    if (!initInternal(DIV_SAMPLE_DEPTH_C219,samples)) return;
    for (unsigned int i=0; i<samples; i++) {
      short s=data16[i];
      unsigned char x=0;
      bool negate=s&0x8000;
      if (negate) {
        s^=0xffff;
      }
      if (s==0) {
        x=0;
      } else if (s>17152) { // 100+
        x=((s-17152)>>9)+100;
      } else {
        int b=bsr(s)-1;
        x=((s-(c219Table[c219HighBitPos[b]]))>>c219ShiftToVal[b])+c219HighBitPos[b];
      }
      if (x>127) x=127;
      dataC219[i]=x|(negate?0x80:0);
    }
  }
  if (NOT_IN_FORMAT(DIV_SAMPLE_DEPTH_IMA_ADPCM)) { // IMA ADPCM
    if (!initInternal(DIV_SAMPLE_DEPTH_IMA_ADPCM,samples)) return;
    int delta[2];
    delta[0]=0;
    delta[1]=0;

    void* codec=adpcm_create_context(1,1,NOISE_SHAPING_OFF,delta);
    if (codec==NULL) {
      logE("oh no IMA encoder could not be created!");
    } else {
      size_t whyPointer=0;
      adpcm_encode_block(codec,dataIMA,&whyPointer,data16,samples);
      if (whyPointer!=lengthIMA) logW("IMA length mismatch! %d -> %d!=%d",(int)samples,(int)whyPointer,(int)lengthIMA);

      adpcm_free_context(codec);
    }
  }
  if (NOT_IN_FORMAT(DIV_SAMPLE_DEPTH_12BIT)) { // 12-bit PCM (MultiPCM)
    if (!initInternal(DIV_SAMPLE_DEPTH_12BIT,samples)) return;
    for (unsigned int i=0, j=0; i<samples; i+=2, j+=3) {
      data12[j+0]=data16[i+0]>>8;
      data12[j+1]=((data16[i+0]>>4)&0xf)|((i+1<samples?(data16[i+1]>>4)&0xf:0)<<4);
      if (i+1<samples) {
        data12[j+2]=data16[i+1]>>8;
      } else {
        data12[j+2]=0;
      }
    }
  }
  if (NOT_IN_FORMAT(DIV_SAMPLE_DEPTH_4BIT)) {
    if (!initInternal(DIV_SAMPLE_DEPTH_4BIT,samples)) return;
    unsigned char _sample=0, sample4=0;
    unsigned short* samplePtr = (unsigned short*)data16;
    for (unsigned int i=0; i<samples; i+=2) {
      _sample=(*samplePtr++^0x8000)>>12;
      sample4=_sample<<4;
      if (i+1<samples) {
        _sample=(*samplePtr++^0x8000)>>12;
        sample4|=_sample;
      }
      data4[i>>1]=sample4;
    }
  }
}

void* DivSample::getCurBuf() {
  switch (depth) {
    case DIV_SAMPLE_DEPTH_1BIT:
      return data1;
    case DIV_SAMPLE_DEPTH_1BIT_DPCM:
      return dataDPCM;
    case DIV_SAMPLE_DEPTH_YMZ_ADPCM:
      return dataZ;
    case DIV_SAMPLE_DEPTH_QSOUND_ADPCM:
      return dataQSoundA;
    case DIV_SAMPLE_DEPTH_ADPCM_A:
      return dataA;
    case DIV_SAMPLE_DEPTH_ADPCM_B:
      return dataB;
    case DIV_SAMPLE_DEPTH_ADPCM_K:
      return dataK;
    case DIV_SAMPLE_DEPTH_8BIT:
      return data8;
    case DIV_SAMPLE_DEPTH_BRR:
      return dataBRR;
    case DIV_SAMPLE_DEPTH_VOX:
      return dataVOX;
    case DIV_SAMPLE_DEPTH_MULAW:
      return dataMuLaw;
    case DIV_SAMPLE_DEPTH_C219:
      return dataC219;
    case DIV_SAMPLE_DEPTH_IMA_ADPCM:
      return dataIMA;
    case DIV_SAMPLE_DEPTH_12BIT:
      return data12;
    case DIV_SAMPLE_DEPTH_4BIT:
      return data4;
    case DIV_SAMPLE_DEPTH_16BIT:
      return data16;
    case DIV_SAMPLE_DEPTH_FCE_DPCM:
      return dataFCE;
    case DIV_SAMPLE_DEPTH_LA32:
      return dataLA32;
    case DIV_SAMPLE_DEPTH_LDPCM:
      return dataLDPCM;
    default:
      return NULL;
  }
  return NULL;
}

unsigned int DivSample::getCurBufLen() {
  switch (depth) {
    case DIV_SAMPLE_DEPTH_1BIT:
      return length1;
    case DIV_SAMPLE_DEPTH_1BIT_DPCM:
      return lengthDPCM;
    case DIV_SAMPLE_DEPTH_YMZ_ADPCM:
      return lengthZ;
    case DIV_SAMPLE_DEPTH_QSOUND_ADPCM:
      return lengthQSoundA;
    case DIV_SAMPLE_DEPTH_ADPCM_A:
      return lengthA;
    case DIV_SAMPLE_DEPTH_ADPCM_B:
      return lengthB;
    case DIV_SAMPLE_DEPTH_ADPCM_K:
      return lengthK;
    case DIV_SAMPLE_DEPTH_8BIT:
      return length8;
    case DIV_SAMPLE_DEPTH_BRR:
      return lengthBRR;
    case DIV_SAMPLE_DEPTH_VOX:
      return lengthVOX;
    case DIV_SAMPLE_DEPTH_MULAW:
      return lengthMuLaw;
    case DIV_SAMPLE_DEPTH_C219:
      return lengthC219;
    case DIV_SAMPLE_DEPTH_IMA_ADPCM:
      return lengthIMA;
    case DIV_SAMPLE_DEPTH_12BIT:
      return length12;
    case DIV_SAMPLE_DEPTH_4BIT:
      return length4;
    case DIV_SAMPLE_DEPTH_16BIT:
      return length16;
    case DIV_SAMPLE_DEPTH_FCE_DPCM:
      return lengthFCE;
    case DIV_SAMPLE_DEPTH_LA32:
      return lengthLA32;
    case DIV_SAMPLE_DEPTH_LDPCM:
      return lengthLDPCM;
    default:
      return 0;
  }
  return 0;
}

DivSampleHistory* DivSample::prepareUndo(bool data, bool doNotPush) {
  DivSampleHistory* h;
  if (data) {
    unsigned char* duplicate;
    if (getCurBuf()==NULL) {
      duplicate=NULL;
    } else {
      duplicate=new unsigned char[getCurBufLen()];
      memcpy(duplicate,getCurBuf(),getCurBufLen());
    }
    h=new DivSampleHistory(duplicate,getCurBufLen(),samples,depth,centerRate,loopStart,loopEnd,loop,brrEmphasis,brrNoFilter,dither,loopMode);
  } else {
    h=new DivSampleHistory(depth,centerRate,loopStart,loopEnd,loop,brrEmphasis,brrNoFilter,dither,loopMode);
  }
  if (!doNotPush) {
    while (!redoHist.empty()) {
      DivSampleHistory* h=redoHist.back();
      delete h;
      redoHist.pop_back();
    }
    if (undoHist.size()>100) undoHist.pop_front();
    undoHist.push_back(h);
  }
  return h;
}

#define applyHistory \
  depth=h->depth; \
  if (h->hasSample) { \
    initInternal(h->depth,h->samples); \
    samples=h->samples; \
\
    if (h->length!=getCurBufLen()) logW("undo buffer length not equal to current buffer length! %d != %d",h->length,getCurBufLen()); \
\
    void* buf=getCurBuf(); \
\
    if (buf!=NULL && h->data!=NULL) { \
      memcpy(buf,h->data,h->length); \
    } \
  } \
  centerRate=h->centerRate; \
  loopStart=h->loopStart; \
  loopEnd=h->loopEnd; \
  loop=h->loop; \
  brrEmphasis=h->brrEmphasis; \
  brrNoFilter=h->brrNoFilter; \
  dither=h->dither; \
  loopMode=h->loopMode;


int DivSample::undo() {
  if (undoHist.empty()) return 0;
  DivSampleHistory* h=undoHist.back();
  DivSampleHistory* redo=prepareUndo(h->hasSample,true);

  int ret=h->hasSample?2:1;

  applyHistory;

  redoHist.push_back(redo);
  delete h;
  undoHist.pop_back();
  return ret;
}

int DivSample::redo() {
  if (redoHist.empty()) return 0;
  DivSampleHistory* h=redoHist.back();
  DivSampleHistory* undo=prepareUndo(h->hasSample,true);

  int ret=h->hasSample?2:1;

  applyHistory;

  undoHist.push_back(undo);
  delete h;
  redoHist.pop_back();
  return ret;
}

DivSample::~DivSample() {
  while (!undoHist.empty()) {
    DivSampleHistory* h=undoHist.back();
    delete h;
    undoHist.pop_back();
  }
  while (!redoHist.empty()) {
    DivSampleHistory* h=redoHist.back();
    delete h;
    redoHist.pop_back();
  }
  if (data8) delete[] data8;
  if (data16) delete[] data16;
  if (data1) delete[] data1;
  if (dataDPCM) delete[] dataDPCM;
  if (dataZ) delete[] dataZ;
  if (dataQSoundA) delete[] dataQSoundA;
  if (dataA) delete[] dataA;
  if (dataB) delete[] dataB;
  if (dataK) delete[] dataK;
  if (dataBRR) delete[] dataBRR;
  if (dataVOX) delete[] dataVOX;
  if (dataMuLaw) delete[] dataMuLaw;
  if (dataC219) delete[] dataC219;
  if (dataIMA) delete[] dataIMA;
  if (data12) delete[] data12;
  if (data4) delete[] data4;
  if (dataFCE) delete[] dataFCE;
  if (dataLA32) delete[] dataLA32;
  if (dataLDPCM) delete[] dataLDPCM;
}
