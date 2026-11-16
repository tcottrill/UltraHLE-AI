// Adapted from Pet-GPT petemu/wx/app.cpp: wxFrame/menu construction,
// wxGLCanvas layout, focus release, file dialogs and fullscreen handling.
// UltraHLE's worker owns emulation and GL; the wx timer only drains UI updates.
#include <wx/wx.h>
#include <wx/glcanvas.h>
#include <wx/listctrl.h>
#include <wx/filename.h>
#include <wx/stdpaths.h>
#include <wx/aboutdlg.h>
#include <wx/dnd.h>
#include <wx/config.h>
#include <wx/notebook.h>
#include <wx/dir.h>
#include <X11/Xlib.h>
#include <signal.h>
#include "wx_bridge.h"
#include "wx_keys.h"
#include "wx_menu_ids.h"
#include "../version.h"
#include <functional>

namespace {
enum { ChooseFolder=wxID_HIGHEST+1, RefreshList, Fullscreen };
volatile sig_atomic_t quitSignal=0, shotSignal=0;
void signal_handler(int sig) {if(sig==SIGUSR1) shotSignal=1;else quitSignal=1;}
wxString text(const std::string& value) {
    auto s=wxString::FromUTF8(value);
    return s.empty() && !value.empty() ? wxString::From8BitData(value.c_str()) : s;
}
class RomDrop final : public wxFileDropTarget {
    std::function<void(const wxString&)> load_;
public:
    explicit RomDrop(std::function<void(const wxString&)> load):load_(std::move(load)) {}
    bool OnDropFiles(wxCoord,wxCoord,const wxArrayString& files) override {
        if(files.size()!=1) return false;
        load_(files.front());return true;
    }
};

class UltraFrame final : public wxFrame {
    wxFrame* game_;
    wxGLCanvas* canvas_;
    wxListCtrl* list_;
    wxTimer timer_;
    uhle::Snapshot state_;
    wxString directory_;
    bool closing_=false, started_=false, modal_=false, housekeeping_=false;
    unsigned revision_=0;
    int resolution_=640;
public:
    UltraFrame():wxFrame(nullptr,wxID_ANY,"UltraHLE",wxDefaultPosition,wxSize(900,500)),timer_(this) {
        BuildMenus();
        list_=new wxListCtrl(this,wxID_ANY,wxDefaultPosition,wxDefaultSize,wxLC_REPORT|wxLC_SINGLE_SEL);
        const char* columns[]={"Name","Country","Size","Filename","Comments"};
        const int widths[]={235,90,75,230,300};
        for(int i=0;i<5;++i) list_->InsertColumn(i,columns[i],wxLIST_FORMAT_LEFT,FromDIP(widths[i]));
        auto* layout=new wxBoxSizer(wxVERTICAL);layout->Add(list_,1,wxEXPAND);SetSizer(layout);
        CreateStatusBar(7);
        int widthsStatus[]={-1,FromDIP(145),FromDIP(95),FromDIP(95),FromDIP(95),FromDIP(95),FromDIP(120)};
        SetStatusWidths(7,widthsStatus);
        const char* status[]={"Starting...","CYCLE","CPU","GFX","SND","IDLE","FPS"};
        for(int i=0;i<7;++i) SetStatusText(status[i],i);
        game_=new wxFrame(this,wxID_ANY,"UltraHLE - Display");
        wxGLAttributes attrs;
        attrs.PlatformDefaults().RGBA().DoubleBuffer().Depth(24).Stencil(8).EndList();
        canvas_=new wxGLCanvas(game_,attrs);
        auto* gameLayout=new wxBoxSizer(wxVERTICAL);gameLayout->Add(canvas_,1,wxEXPAND);game_->SetSizer(gameLayout);
        game_->SetClientSize(640,480);
        game_->CentreOnParent();
        canvas_->Bind(wxEVT_PAINT,[this](wxPaintEvent&){
            wxPaintDC dc(canvas_);
            if(state_.ready && !closing_ && !state_.running) uhle::request(uhle::Action::Repaint);
        });
        canvas_->Bind(wxEVT_SIZE,[this](wxSizeEvent& e){
            const auto size=canvas_->GetClientSize();
            const double scale=canvas_->GetContentScaleFactor();
            wxgl_size(std::max(1,int(size.x*scale)),std::max(1,int(size.y*scale)));e.Skip();
            if(state_.ready && !closing_ && !state_.running) uhle::request(uhle::Action::Repaint);
        });
        canvas_->Bind(wxEVT_KEY_DOWN,[this](wxKeyEvent& e){
            if(!Shortcut(e)) {pad_linux_virtual_key(wx_pad_key(e.GetKeyCode()),true);}
        });
        canvas_->Bind(wxEVT_KEY_UP,[](wxKeyEvent& e){pad_linux_virtual_key(wx_pad_key(e.GetKeyCode()),false);});
        canvas_->Bind(wxEVT_KILL_FOCUS,[](wxFocusEvent& e){pad_linux_releaseall();e.Skip();});
        canvas_->Bind(wxEVT_LEFT_DOWN,[this](wxMouseEvent&){canvas_->SetFocus();});
        game_->Bind(wxEVT_CLOSE_WINDOW,[this](wxCloseEvent& e){
            e.Veto();
            if(!closing_) uhle::request(uhle::Action::Stop);
        });
        game_->Bind(wxEVT_CHAR_HOOK,[this](wxKeyEvent& e){if(!Shortcut(e)) e.Skip();});
        Bind(wxEVT_MENU,&UltraFrame::OnMenu,this);
        Bind(wxEVT_TIMER,&UltraFrame::OnTimer,this);
        Bind(wxEVT_CLOSE_WINDOW,[this](wxCloseEvent& e){
            if(!started_) {game_->Destroy();e.Skip();return;}
            if(state_.done) {e.Skip();return;}
            e.Veto();if(closing_) return;
            closing_=true;pad_linux_releaseall();SetStatusText("Stopping emulation...");
            uhle::request(uhle::Action::Quit);
        });
        Bind(wxEVT_MENU_OPEN,[](wxMenuEvent& e){pad_linux_releaseall();e.Skip();});
        list_->Bind(wxEVT_LIST_ITEM_ACTIVATED,[this](wxListEvent& e){
            if(state_.ready && e.GetIndex()>=0 && size_t(e.GetIndex())<state_.roms->size()) Load(text((*state_.roms)[e.GetIndex()].path));
        });
        SetDropTarget(new RomDrop([this](const wxString& path){Load(path);}));
        directory_=text(uhle::rom_directory());
        if(!getenv("ULTRAHLE_ROMS")) wxConfigBase::Get()->Read("RomFolder",&directory_,directory_);
        SetMinSize(FromDIP(wxSize(700,300)));Centre();Show();
        // Realize the native GL drawable before starting the worker. GTK keeps
        // it realized when hidden, so the context survives Stop/Start.
        game_->Show();
        CallAfter([this]{
            auto target=canvas_->GetXWindow();
            if(!target) {wxMessageBox("Cannot create an X11 OpenGL canvas.","UltraHLE",wxOK|wxICON_ERROR,this);Close();return;}
            wxgl_target(target);game_->Hide();
            uhle::start_worker();started_=true;
            timer_.Start(50);
        });
        UpdateMenus();
    }
private:
    void BuildMenus() {
        auto* bar=new wxMenuBar;
        auto* file=new wxMenu;
        file->Append(IDM_FILE_OPEN,"&Open...\tCtrl+O");file->AppendSeparator();
        file->Append(IDM_FILE_LOADSTATE,"&Load State...\tShift+F9");
        file->Append(IDM_FILE_SAVESTATE,"&Save State...\tShift+F6");file->AppendSeparator();
        file->Append(IDM_FILE_QUICKLOAD,"Quicklo&ad 'ultra.sav'\tF9");
        file->Append(IDM_FILE_QUICKSAVE,"Quicksa&ve 'ultra.sav'\tF6");file->AppendSeparator();
        file->Append(ChooseFolder,"ROM &Folder...");file->Append(RefreshList,"&Refresh ROM List\tCtrl+R");file->AppendSeparator();
        file->Append(IDM_FILE_EXIT,"E&xit");bar->Append(file,"&File");
        auto* emu=new wxMenu;
        emu->Append(IDM_EMULATION_START,"&Start\tF5");
        emu->Append(IDM_EMULATION_STOP,"S&top\tEsc");
        emu->AppendCheckItem(IDM_EMULATION_PAUSE,"&Pause\tF7");
        emu->Append(IDM_EMULATION_RESET,"&Reset");emu->Append(IDM_EMULATION_UNLOCK,"&Unlock");bar->Append(emu,"&Emulation");
        auto* options=new wxMenu;
        options->AppendCheckItem(IDM_OPTIONS_ENABLESOUND,"&Sound Emulation");options->AppendSeparator();
        options->AppendCheckItem(IDM_OPTIONS_ENABLEGRAPHICS,"&Graphics Emulation");
        auto* resolution=new wxMenu;
        resolution->AppendRadioItem(IDM_SCREENRES_512x384,"&512 x 384");
        resolution->AppendRadioItem(IDM_SCREENRES_640x480,"&640 x 480");
        resolution->AppendRadioItem(IDM_SCREENRES_800x600,"&800 x 600");
        resolution->AppendRadioItem(IDM_SCREENRES_1024x768,"&1024 x 768");
        options->AppendSubMenu(resolution,"Screen &Resolution");
        options->AppendCheckItem(IDM_OPTIONS_WIREFRAME,"&Wireframe\tCtrl+W");
        options->Append(IDM_OPTIONS_SCREENSHOT,"S&creenshot\tF10");
        options->AppendCheckItem(Fullscreen,"&Fullscreen\tF11");bar->Append(options,"&Options");
        auto* controllers=new wxMenu;controllers->Append(IDM_CONTROLLER_CONFIGURE,"&Configure...");bar->Append(controllers,"&Controllers");
        auto* help=new wxMenu;help->Append(IDM_HELP_HELPTOPICS,"&Help Topics");help->Enable(IDM_HELP_HELPTOPICS,false);
        help->AppendSeparator();help->Append(IDM_HELP_ABOUT,"&About UltraHLE...");bar->Append(help,"&Help");SetMenuBar(bar);
        wxAcceleratorEntry extra[]={{wxACCEL_NORMAL,WXK_F12,IDM_OPTIONS_SCREENSHOT},{wxACCEL_ALT,WXK_RETURN,Fullscreen}};
        SetAcceleratorTable(wxAcceleratorTable(2,extra));
    }
    bool Shortcut(wxKeyEvent& event) {
        int id=0;
        switch(event.GetKeyCode()) {
        case WXK_ESCAPE:id=IDM_EMULATION_STOP;break;
        case WXK_F5:id=IDM_EMULATION_START;break;
        case WXK_F6:id=event.ShiftDown()?IDM_FILE_SAVESTATE:IDM_FILE_QUICKSAVE;break;
        case WXK_F7:id=IDM_EMULATION_PAUSE;break;
        case WXK_F9:id=event.ShiftDown()?IDM_FILE_LOADSTATE:IDM_FILE_QUICKLOAD;break;
        case WXK_F10:case WXK_F12:id=IDM_OPTIONS_SCREENSHOT;break;
        case WXK_F11:id=Fullscreen;break;
        case WXK_RETURN:if(event.AltDown()) id=Fullscreen;break;
        case 'O':if(event.ControlDown()) id=IDM_FILE_OPEN;break;
        case 'W':if(event.ControlDown()) id=IDM_OPTIONS_WIREFRAME;break;
        }
        if(!id) return false;
        if(!event.IsAutoRepeat() && GetMenuBar()->IsEnabled(id)) {
            wxCommandEvent command(wxEVT_MENU,id);
            if(id==IDM_OPTIONS_WIREFRAME) command.SetInt(!state_.wireframe);
            OnMenu(command);
        }
        return true;
    }
    void Load(const wxString& path) {
        if(!state_.ready || closing_) return;
        auto filename=wxFileName(path);filename.MakeAbsolute();
        auto full=filename.GetFullPath().ToStdString(wxConvUTF8);
        if(uhle::file_command("rom",full).empty()) {PathError();return;}
        pad_linux_releaseall();uhle::request(uhle::Action::Open,full);
    }
    void PathError() {wxMessageBox("This filename cannot be passed to the emulator. Use a path shorter than 256 UTF-8 bytes without double quotes, semicolons or line breaks.","Unsupported filename",wxOK|wxICON_ERROR,this);}
    void FileDialog(bool rom,bool save) {
        pad_linux_releaseall();modal_=true;
        wxFileDialog dialog(this,rom?"Open ROM Image":save?"Save Emulator State":"Load Emulator State",
            rom?directory_:wxString(),save?"ultra.sav":"",
            rom?"N64 ROM images (*.z64;*.v64;*.n64;*.rom;*.bin;*.u64;*.mov;*.zip)|*.z64;*.v64;*.n64;*.rom;*.bin;*.u64;*.mov;*.zip|All files|*":"Saved states (*.sav)|*.sav|All files|*",
            save?wxFD_SAVE|wxFD_OVERWRITE_PROMPT:wxFD_OPEN|wxFD_FILE_MUST_EXIST);
        if(dialog.ShowModal()==wxID_OK) {
            if(rom) Load(dialog.GetPath());
            else {
                auto cmd=uhle::file_command(save?"save":"load",dialog.GetPath().ToStdString(wxConvUTF8));
                if(cmd.empty()) PathError();else uhle::request(uhle::Action::Command,cmd);
            }
        }
        modal_=false;
    }
    void Controllers() {
        pad_linux_releaseall();modal_=true;
        wxDialog dialog(this,wxID_ANY,"Controller Configuration");
        auto* outer=new wxBoxSizer(wxVERTICAL);
        auto* tabs=new wxNotebook(&dialog,wxID_ANY);
        auto* panel=new wxPanel(tabs);tabs->AddPage(panel,"Controller 1");
        auto* grid=new wxFlexGridSizer(4,FromDIP(6),FromDIP(20));
        const char* mappings[][2]={{"Start","S"},{"A","A"},{"B","X"},{"Z","Z"},{"L","C"},{"R","V"},
            {"C Up / Down","I / K"},{"C Left / Right","F / L"},{"D Up / Down","T / G"},{"D Left / Right","F or J / H"},
            {"Analog Up / Down","Up / Down"},{"Analog Left / Right","Left / Right"},{"Slower","Shift"},{"Much slower","Ctrl"}};
        for(const auto& row:mappings) {grid->Add(new wxStaticText(panel,wxID_ANY,row[0]),0,wxALIGN_CENTER_VERTICAL);grid->Add(new wxTextCtrl(panel,wxID_ANY,row[1],wxDefaultPosition,FromDIP(wxSize(125,-1)),wxTE_READONLY));}
        auto* content=new wxBoxSizer(wxVERTICAL);content->Add(grid,0,wxALL,FromDIP(12));
        auto* stickRow=new wxBoxSizer(wxHORIZONTAL);
        stickRow->Add(new wxStaticText(panel,wxID_ANY,"Analog stick:"),0,wxALIGN_CENTER_VERTICAL|wxRIGHT,FromDIP(10));
        auto* stick=new wxChoice(panel,wxID_ANY);
        stick->Append("Keyboard");stick->Append("Joystick");stick->SetSelection(state_.joystick?1:0);
        stickRow->Add(stick,1);content->Add(stickRow,0,wxEXPAND|wxALL,FromDIP(12));
        content->Add(new wxStaticText(panel,wxID_ANY,"Keyboard mappings above reflect the current emulator core.\nConnected gamepads are detected automatically on ports 1-4.\nLeft stick: analog; A: A; X/B: B; left trigger: Z\nRight stick: C buttons; shoulders/right trigger: L/R\nD-pad: D buttons; Start: Start"),0,wxALL,FromDIP(12));
        panel->SetSizer(content);outer->Add(tabs,1,wxEXPAND|wxALL,FromDIP(10));
        outer->Add(dialog.CreateButtonSizer(wxOK|wxCANCEL),0,wxEXPAND|wxALL,FromDIP(10));
        dialog.SetSizerAndFit(outer);dialog.CentreOnParent();
        if(dialog.ShowModal()==wxID_OK) {
            const bool joystick=stick->GetSelection()==1;
            wxConfigBase::Get()->Write("Joystick",joystick);
            uhle::request(uhle::Action::Controller,joystick?"1":"0");
        }
        modal_=false;
    }
    void ToggleFullscreen() {
        if(!game_->IsShown()) return;
        game_->ShowFullScreen(!game_->IsFullScreen());
        canvas_->SetCursor(game_->IsFullScreen()?wxCursor(wxCURSOR_BLANK):wxNullCursor);
        canvas_->SetFocus();
    }
    void OnMenu(wxCommandEvent& event) {
        using uhle::Action;
        const int id=event.GetId();
        if(id==IDM_FILE_EXIT) {Close();return;}
        if(id==IDM_HELP_ABOUT) {
            modal_=true;wxAboutDialogInfo info;info.SetName("UltraHLE");info.SetVersion("1.0.0");
            info.SetDescription("Ultra64 High Level Emulator\nLinux wxWidgets frontend\nModifications by freeflow\n\nNintendo is in no way affiliated with the UltraHLE Emulator.");
            info.SetCopyright("Copyright (c) Epsilon and RealityMan, 1999");wxAboutBox(info,this);modal_=false;return;
        }
        if(closing_ || !state_.ready) return;
        switch(id) {
        case IDM_FILE_OPEN:FileDialog(true,false);break;
        case IDM_FILE_LOADSTATE:FileDialog(false,false);break;
        case IDM_FILE_SAVESTATE:FileDialog(false,true);break;
        case IDM_FILE_QUICKLOAD:uhle::request(Action::Command,"load");break;
        case IDM_FILE_QUICKSAVE:uhle::request(Action::Command,"save");break;
        case IDM_EMULATION_START:uhle::request(Action::Start);break;
        case IDM_EMULATION_STOP:uhle::request(Action::Stop);break;
        case IDM_EMULATION_PAUSE:uhle::request(Action::Pause);break;
        case IDM_EMULATION_RESET:uhle::request(Action::Command,"reset");break;
        case IDM_EMULATION_UNLOCK:uhle::request(Action::Command,"event all");break;
        case IDM_OPTIONS_ENABLESOUND:uhle::request(Action::Command,event.IsChecked()?"sound 1":"sound 0");break;
        case IDM_OPTIONS_ENABLEGRAPHICS:uhle::request(Action::Command,event.IsChecked()?"graphics 1":"graphics 0;hide3dfx");break;
        case IDM_OPTIONS_WIREFRAME:uhle::request(Action::Command,event.IsChecked()?"wireframe 1":"wireframe 0");break;
        case IDM_OPTIONS_SCREENSHOT:uhle::request(Action::Screenshot);break;
        case IDM_CONTROLLER_CONFIGURE:Controllers();break;
        case IDM_SCREENRES_512x384:uhle::request(Action::Command,"resolution 512");break;
        case IDM_SCREENRES_640x480:uhle::request(Action::Command,"resolution 640");break;
        case IDM_SCREENRES_800x600:uhle::request(Action::Command,"resolution 800");break;
        case IDM_SCREENRES_1024x768:uhle::request(Action::Command,"resolution 1024");break;
        case Fullscreen:ToggleFullscreen();break;
        case RefreshList:uhle::request(Action::Scan,directory_.ToStdString(wxConvUTF8));break;
        case ChooseFolder: {
            modal_=true;wxDirDialog dialog(this,"Choose ROM folder",directory_);
            if(dialog.ShowModal()==wxID_OK) {directory_=dialog.GetPath();wxConfigBase::Get()->Write("RomFolder",directory_);uhle::request(Action::Scan,directory_.ToStdString(wxConvUTF8));}
            modal_=false;break;
        }
        }
    }
    void UpdateMenus() {
        auto* menu=GetMenuBar();bool ready=state_.ready && !closing_;
        for(int id:std::initializer_list<int>{IDM_FILE_OPEN,ChooseFolder,RefreshList,IDM_OPTIONS_ENABLESOUND,IDM_OPTIONS_ENABLEGRAPHICS,
                IDM_OPTIONS_WIREFRAME,IDM_CONTROLLER_CONFIGURE,IDM_SCREENRES_512x384,IDM_SCREENRES_640x480,
                IDM_SCREENRES_800x600,IDM_SCREENRES_1024x768}) menu->Enable(id,ready);
        for(int id:{IDM_FILE_LOADSTATE,IDM_FILE_SAVESTATE,IDM_FILE_QUICKLOAD,IDM_FILE_QUICKSAVE,
                IDM_EMULATION_START,IDM_EMULATION_STOP,IDM_EMULATION_PAUSE,IDM_EMULATION_RESET,IDM_EMULATION_UNLOCK,IDM_OPTIONS_SCREENSHOT}) menu->Enable(id,ready && state_.loaded);
        menu->Check(IDM_EMULATION_PAUSE,state_.loaded && !state_.running);
        menu->Check(IDM_OPTIONS_ENABLESOUND,state_.sound);menu->Check(IDM_OPTIONS_ENABLEGRAPHICS,state_.graphics);
        menu->Check(IDM_OPTIONS_WIREFRAME,state_.wireframe);menu->Check(Fullscreen,game_->IsFullScreen());
        menu->Enable(Fullscreen,ready && game_->IsShown());
        int id=state_.width==512?IDM_SCREENRES_512x384:state_.width==800?IDM_SCREENRES_800x600:state_.width==1024?IDM_SCREENRES_1024x768:IDM_SCREENRES_640x480;
        menu->Check(id,true);
    }
    void OnTimer(wxTimerEvent&) {
        if(quitSignal) {quitSignal=0;Close();}
        if(shotSignal) {shotSignal=0;uhle::request(uhle::Action::Screenshot);}
        auto next=uhle::snapshot();
        // Retain messages while a modal dialog owns the event loop.
        next.messages.insert(next.messages.begin(),state_.messages.begin(),state_.messages.end());
        state_=std::move(next);
        if(state_.ready && !housekeeping_ && !closing_) {
            housekeeping_=true;
            uhle::request(uhle::Action::Controller,wxConfigBase::Get()->ReadBool("Joystick",false)?"1":"0");
            if(wxDirExists(directory_)) uhle::request(uhle::Action::Scan,directory_.ToStdString(wxConvUTF8));
        }
        if(state_.done) {
            if(modal_) return;
            timer_.Stop();uhle::join_worker();closing_=true;
            for(const auto& m:state_.messages) wxMessageBox(text(m.text),text(m.title),wxOK|wxICON_ERROR,this);
            game_->Destroy();Destroy();return;
        }
        if(state_.visible==1 && !closing_) {game_->Show();canvas_->SetFocus();}
        if(state_.visible==0) {game_->ShowFullScreen(false);game_->Hide();Raise();}
        if(resolution_!=state_.width) {resolution_=state_.width;game_->SetClientSize(state_.width,state_.height);}
        if(state_.fullscreen) ToggleFullscreen();
        if(state_.list_revision!=revision_) {
            revision_=state_.list_revision;list_->Freeze();list_->DeleteAllItems();
            for(const auto& rom:*state_.roms) {
                long row=list_->InsertItem(list_->GetItemCount(),text(rom.title));
                list_->SetItem(row,1,text(rom.region));list_->SetItem(row,2,wxString::Format("%d Mbit",rom.mbit));
                list_->SetItem(row,3,text(rom.path));list_->SetItem(row,4,text(rom.comment));
            }
            list_->Thaw();SetTitle(wxString::Format("UltraHLE - %zu ROMs",state_.roms->size()));
        }
        if(!closing_) {
            SetStatusText(!state_.ready?"Starting...":state_.running?"Running":state_.loaded?"Stopped / paused":"Ready - open a ROM",0);
            for(int i=1;i<7;++i) if(!state_.status[i].empty()) SetStatusText(text(state_.status[i]),i);
        }
        UpdateMenus();
        if(!modal_ && !closing_ && !state_.messages.empty()) {
            auto messages=std::move(state_.messages);state_.messages.clear();modal_=true;
            for(const auto& m:messages) wxMessageBox(text(m.text),text(m.title),wxOK|wxICON_INFORMATION,this);
            modal_=false;
        }
    }
};
class UltraApp final : public wxApp {
public:
    bool OnInit() override {
        SetAppName("UltraHLE");
        std::string commandline;
        for(int i=0;i<argc;++i) {if(i) commandline+=' ';commandline+='"'+wxString(argv[i]).ToStdString(wxConvUTF8)+'"';}
        uhle::initialize(commandline);
        wxGLCanvas::PreferGLX();
        SetTopWindow(new UltraFrame);return true;
    }
};
}
wxIMPLEMENT_APP_NO_MAIN(UltraApp);
int main(int argc,char** argv) {
    // Keep the existing Linux X11/XWayland renderer backend. Native Wayland
    // needs a separate EGL port; do not silently construct an incompatible canvas.
    setenv("GDK_BACKEND","x11",1);XInitThreads();
    signal(SIGINT,signal_handler);signal(SIGTERM,signal_handler);signal(SIGUSR1,signal_handler);
    return wxEntry(argc,argv);
}
