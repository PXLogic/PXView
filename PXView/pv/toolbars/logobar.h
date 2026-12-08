/*
 * This file is part of the PXView project.
 * PXView is based on DSView.
 * PXView is based on PulseView.
 *
 * Copyright (C) 2013 DreamSourceLab <support@dreamsourcelab.com>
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
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301 USA
 */


#ifndef PXVIEW_PV_TOOLBARS_LOGOBAR_H
#define PXVIEW_PV_TOOLBARS_LOGOBAR_H

#include <QToolBar> 
#include <QAction>
#include <QMenu>
#include <libsigrok/libsigrok.h> 
#include <QPushButton>

#include "pv/session/sigsession.h"
#include "pv/interface/icallbacks.h"
#include "pv/ui/xtoolbutton.h"
#include "pv/ui/uimanager.h"

namespace pv {
namespace toolbars {

//The tool button for help,is a ui class,referenced by MainWindow
//TODO: switch language,submit bug descript,
class LogoBar : public QToolBar, public IUiWindow
{
    Q_OBJECT

public:
    explicit LogoBar(SigSession *session, QWidget *parent = 0);
    ~LogoBar();

    void enable_toggle(bool enable);

   //show the hardware device conneted status with logo picture
    void dsl_connected(bool conn);

    inline void set_mainform_callback(IMainForm *callback){
        _mainForm = callback;
    }
    // QAction *_about;
    // QAction *_manual;
    // QAction *_issue;
    // QAction *_update;
    // QAction *_log;
private:
    void retranslateUi();
    void reStyle();
    void open_developer_manual();

    //IUiWindow
    void UpdateLanguage() override;
    void UpdateTheme() override;
    void UpdateFont() override;

signals: 
    //post event message to open user help document, MainWindow class receive it
    void sig_open_doc(); 

private slots:
    void on_actionEn_triggered();
    void on_actionCn_triggered();
    void on_actionTraditional_triggered();
    void on_actionAbout_triggered();
    void on_actionIssue_triggered();
    void on_action_update();
    // CH32H417 固件升级(IAP)：打开 IAPDialog
    void on_action_iap_triggered();

// private:
public:
    bool _enable;
    bool _connected;
    SigSession *_session;
    

    XToolButton _logo_button;

    QMenu *_menu;

    QMenu *_language;
    QAction *_action_en;
    QAction *_action_cn;
    QAction *_action_traditional;

    QAction *_about;
    QAction *_manual;
    QAction *_developer_manual;
    QAction *_issue;
    QAction *_update;
    QAction *_iap;

    IMainForm *_mainForm;
};

} // namespace toolbars
} // namespace pv

#endif // PXVIEW_PV_TOOLBARS_LOGOBAR_H
