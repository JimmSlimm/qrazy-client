// Independent native-drawn recovery card, available even without a renderer.
// No borrowed CEF resources and no foreign recovery document/native bridge.
// Draws BGRA pixels of size w x h; lw x lh is the window's logical size, which mouse clicks use.
void RecoveryCard(uint32_t* pixels,int w,int h,int lw,int lh,const char* title,const char* action,bool confirmation=false,const char* update="CHECK FOR UPDATE") {
  const char* alphabet="ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789- .";
  const uint64_t glyphs[]={
    0x1f111f110e,0x0f110f110f,0x0e1101010e,0x0f1111110f,0x1f011f011f,0x01011f011f,
    0x0e1119010e,0x11111f1111,0x0e0404040e,0x0611090808,0x1111090511,0x1f01010101,
    0x1111151b11,0x1111191511,0x0e1111110e,0x01010f110f,0x161915110e,0x11090f110f,
    0x0f100e011e,0x040404041f,0x0e11111111,0x040a111111,0x111b151111,0x110a040a11,
    0x0404040a11,0x1f0204081f,0x0e1315150e,0x0e04040604,0x1f020c110e,0x0e111c100f,
    0x10101f1212,0x0f101f011f,0x0e110f010e,0x020408101f,0x0e110e110e,0x0e101e110e,
    0x00001f0000,0,0x0400000000};
  uint32_t color=0;
  auto rgb=[](float r,float g,float b){return 0xff000000u|static_cast<uint32_t>(r*255+.5f)<<16|static_cast<uint32_t>(g*255+.5f)<<8|static_cast<uint32_t>(b*255+.5f);};
  auto fill=[&](int x,int y,int width,int height){
    const int x0=std::max(x,0),y0=std::max(y,0),x1=std::min(x+width,w),y1=std::min(y+height,h);
    for(int row=y0;row<y1&&x1>x0;++row)std::fill(pixels+static_cast<size_t>(row)*w+x0,pixels+static_cast<size_t>(row)*w+x1,color);};
  color=rgb(.025f,.045f,.085f);fill(0,0,w,h);
  auto text=[&](const char* str,int center,int y,int scale){int len=static_cast<int>(strlen(str)),x=std::max(12,center-len*3*scale);
    for(int i=0;str[i];++i){const char* found=strchr(alphabet,str[i]);uint64_t bits=found?glyphs[found-alphabet]:0;
      for(int row=0;row<5;++row)for(int col=0;col<5;++col)if((bits>>(row*8+col))&1)fill(x+i*6*scale+col*scale,y+row*scale,scale,scale);}};
  color=rgb(.98f,.75f,.14f);text(title,w/2,h/2-55,std::max(2,std::min(4,w/150)));
  color=rgb(.85f,.9f,1);text(action,w/2,h/2+15,std::max(2,std::min(3,w/220)));
  text(confirmation?"ESC CANCEL - ENTER INSTALL":"ALT-F4 TO CLOSE",w/2,h/2+65,2);
  if(lw<=0||lh<=0)return;
  auto button=[&](int x,int width,const char* label,int down=0){color=rgb(.18f,.24f,.33f);fill(x*w/lw,(lh/2+85+down)*h/lh,width*w/lw,40*h/lh);
    color=rgb(.98f,.75f,.14f);text(label,(x+width/2)*w/lw,(lh/2+98+down)*h/lh,2);};
  if(confirmation){button(lw/2-250,240,"CANCEL");button(lw/2+10,240,"CLOSE AND INSTALL");}else{button(lw/2-130,260,"RETRY NOW");button(lw/2-250,320,update,50);button(lw/2+80,170,"QUIT",50);}
}
