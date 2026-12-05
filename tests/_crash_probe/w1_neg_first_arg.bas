Attribute VB_Name = "W1"
Option Explicit

Sub T()
    Dim o As Object
    Dim i As Long
    For i = 1 To 2
        With o
            .Add -10
        End With
    Next i
End Sub
