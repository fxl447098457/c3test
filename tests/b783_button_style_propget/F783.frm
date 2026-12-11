VERSION 5.00
Begin VB.Form F783 
   Caption         =   "B783 Style Test"
   ClientHeight    =   765
   ClientLeft      =   120
   ClientTop       =   465
   ClientWidth     =   3495
   LinkTopic       =   "Form1"
   ScaleHeight     =   765
   ScaleWidth      =   3495
   StartUpPosition =   3  'Windows Default
   Begin VB.CommandButton Command1 
      Caption         =   "Test"
      Height          =   495
      Left            =   120
      TabIndex        =   0
      Top             =   120
      Width           =   1215
   End
End
Attribute VB_Name = "F783"
Attribute VB_GlobalNameSpace = False
Attribute VB_Creatable = False
Attribute VB_PredeclaredId = True
Attribute VB_Exposed = False
Option Explicit

Private Sub Form_Load()
    Dim obj As Object
    Set obj = Command1
    Dim s As Long
    s = obj.Style
    If s = 0 Then
        Open App.Path & "\b783.txt" For Output As #1
        Print #1, "B783-PASS"
        Close #1
    End If
    Me.Hide
    Unload Me
End Sub
